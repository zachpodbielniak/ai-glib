/*
 * ai-config.c - Configuration management for ai-glib
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-config.h"
#include "core/ai-error.h"
#include "core/ai-update-status.h"
#include "keys/ai-keymap.h"

#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <string.h>
#include <yaml.h>

/* libyaml retains quoted empty/null strings that yaml-glib currently loses. */
static void
config_yaml_free(yaml_document_t *document)
{
	yaml_document_delete(document);
	g_free(document);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(yaml_document_t, config_yaml_free)

static gboolean config_yaml_validate(yaml_document_t *document);

/* Require a single mapping and consume the entire stream before any write. */
static yaml_document_t *
config_yaml_parse(const gchar *data, gsize length, GError **error)
{
	yaml_parser_t parser;
	yaml_document_t extra;
	g_autoptr(yaml_document_t) document = g_new0(yaml_document_t, 1);
	yaml_node_t *root;
	gboolean valid = FALSE;

	if (!yaml_parser_initialize(&parser))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Cannot initialize YAML parser");
		return NULL;
	}
	yaml_parser_set_input_string(&parser, (const unsigned char *)data, length);
	if (!yaml_parser_load(&parser, document))
		goto done;
	root = yaml_document_get_root_node(document);
	if (root == NULL || root->type != YAML_MAPPING_NODE)
		goto done;
	if (!yaml_parser_load(&parser, &extra))
		goto done;
	valid = yaml_document_get_root_node(&extra) == NULL && config_yaml_validate(document);
	yaml_document_delete(&extra);
done:
	if (!valid)
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Config must contain one valid YAML mapping: %s",
		            parser.problem != NULL ? parser.problem : "invalid document structure");
	yaml_parser_delete(&parser);
	return valid ? (yaml_document_t *)g_steal_pointer(&document) : NULL;
}

/* The emitter writes to memory, leaving atomic replacement to GIO. */
static int
config_yaml_output(void *data, unsigned char *buffer, size_t size)
{
	g_string_append_len((GString *)data, (const gchar *)buffer, size);
	return 1;
}

/* The enum parser's Claude fallback must not hide invalid configuration. */
static AiProviderType
config_parse_provider(const gchar *name)
{
	AiProviderType provider;

	if (name == NULL || name[0] == '\0')
		return (AiProviderType)-1;
	provider = ai_provider_type_from_string(name);
	if (provider == AI_PROVIDER_CLAUDE &&
	    g_ascii_strcasecmp(name, "claude") != 0 &&
	    g_ascii_strcasecmp(name, "anthropic") != 0)
		return (AiProviderType)-1;
	return provider;
}

/* Return node ids, which remain valid when libyaml reallocates its node array. */
static gint
config_yaml_member(yaml_document_t *document, gint mapping, const gchar *name)
{
	yaml_node_t *node;
	yaml_node_pair_t *pair;

	if (mapping == 0)
		return 0;
	node = yaml_document_get_node(document, mapping);
	if (node == NULL || node->type != YAML_MAPPING_NODE)
		return 0;
	for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
	{
		yaml_node_t *key = yaml_document_get_node(document, pair->key);
		if (key->type == YAML_SCALAR_NODE &&
		    g_str_equal((const gchar *)key->data.scalar.value, name))
			return pair->value;
	}
	return 0;
}

/* Keep quoted null strings literal while empty and YAML null models mean native. */
static const gchar *
config_yaml_model(yaml_node_t *node)
{
	const gchar *value = (const gchar *)node->data.scalar.value;

	if (g_str_equal((const gchar *)node->tag, YAML_NULL_TAG) ||
	    (node->data.scalar.style == YAML_PLAIN_SCALAR_STYLE &&
	     (g_ascii_strcasecmp(value, "null") == 0 || g_str_equal(value, "~"))))
		return "";
	return value;
}

/* Visit each node once; active nodes detect cycles, and the depth bound protects
 * both this walk and the recursive yaml-glib conversion that follows it. */
static gboolean
config_yaml_acyclic(yaml_document_t *document, gint id, guint8 *state, guint depth)
{
	yaml_node_t *node;
	yaml_node_pair_t *pair;
	yaml_node_item_t *item;

	if (depth > 128 || state[id] == 1)
		return FALSE;
	if (state[id] == 2)
		return TRUE;
	state[id] = 1;
	node = yaml_document_get_node(document, id);
	if (node->type == YAML_MAPPING_NODE)
	{
		for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
		{
			if (!config_yaml_acyclic(document, pair->key, state, depth + 1) ||
			    !config_yaml_acyclic(document, pair->value, state, depth + 1))
				return FALSE;
		}
	}
	else if (node->type == YAML_SEQUENCE_NODE)
	{
		for (item = node->data.sequence.items.start; item < node->data.sequence.items.top; item++)
		{
			if (!config_yaml_acyclic(document, *item, state, depth + 1))
				return FALSE;
		}
	}
	state[id] = 2;
	return TRUE;
}

/*
 * The applications that get a defaults scope of their own.
 *
 * One table rather than a comparison written out at each of the six
 * places that needed one. When `ai-gui` was added, five of those six
 * were found by grep and the sixth -- the YAML validator's own list --
 * was not, so a config naming the new app validated as an unknown key
 * and was rejected on load. The index into this table is the index into
 * app_providers and app_models, which is what keeps them in step.
 */
static const gchar *const AI_CONFIG_APPS[] = { "ai", "ai-tui", "ai-gui", "ai-call" };

static gint
config_app_index(const gchar *app)
{
	gsize i;

	if (app == NULL)
		return -1;

	for (i = 0; i < G_N_ELEMENTS(AI_CONFIG_APPS); i++)
	{
		if (g_str_equal(app, AI_CONFIG_APPS[i]))
			return (gint)i;
	}

	return -1;
}

/* A scalar that is exactly `true` or `false`. */
static gboolean
config_yaml_is_boolean(yaml_document_t *document, gint id)
{
	yaml_node_t *node = yaml_document_get_node(document, id);

	return node->type == YAML_SCALAR_NODE &&
	       (g_str_equal((const gchar *)node->data.scalar.value, "true") ||
	        g_str_equal((const gchar *)node->data.scalar.value, "false"));
}

/*
 * updates: {check, interval, upstream, source-dir, run-tests}.
 *
 * Checked here, with the rest of the file, so a typo rejects the whole
 * config on load rather than being read as "no preference" -- the same
 * rule as every other key. An interval is plain seconds.
 */
static gboolean
config_yaml_validate_updates(yaml_document_t *document)
{
	gint updates_id = config_yaml_member(document, 1, "updates");
	gint value_id;
	yaml_node_t *node;
	const gchar *text;

	if (updates_id == 0)
		return TRUE;
	if (yaml_document_get_node(document, updates_id)->type != YAML_MAPPING_NODE)
		return FALSE;
	value_id = config_yaml_member(document, updates_id, "check");
	if (value_id != 0 && !config_yaml_is_boolean(document, value_id))
		return FALSE;
	value_id = config_yaml_member(document, updates_id, "run-tests");
	if (value_id != 0 && !config_yaml_is_boolean(document, value_id))
		return FALSE;
	value_id = config_yaml_member(document, updates_id, "interval");
	if (value_id != 0)
	{
		guint64 seconds;

		node = yaml_document_get_node(document, value_id);
		if (node->type != YAML_SCALAR_NODE)
			return FALSE;
		text = (const gchar *)node->data.scalar.value;
		if (!g_ascii_string_to_unsigned(text, 10, 0, G_MAXUINT, &seconds, NULL))
			return FALSE;
	}
	value_id = config_yaml_member(document, updates_id, "upstream");
	if (value_id != 0 && yaml_document_get_node(document, value_id)->type != YAML_SCALAR_NODE)
		return FALSE;
	value_id = config_yaml_member(document, updates_id, "source-dir");
	if (value_id != 0 && yaml_document_get_node(document, value_id)->type != YAML_SCALAR_NODE)
		return FALSE;
	return TRUE;
}

/* ui.which-key-delay is at most a minute. */
#define CONFIG_WHICH_KEY_DELAY_MAX (60000)

/*
 * ui: {keymap, bindings, which-key-delay}, at the top for every
 * application or under apps.NAME for one.
 *
 * Checked here with the rest of the file: a misspelled profile or a
 * binding that is not one rejects it on load, as every other key does. An
 * unknown action's name is not an error: the file is shared, and the
 * other frontend may have that action.
 */
static gboolean
config_yaml_validate_ui(yaml_document_t *document, gint scope)
{
	static const gchar *const profiles[] = { "none", "doom", "emacs", "vim", NULL };
	gint ui_id = config_yaml_member(document, scope, "ui");
	gint value_id;
	yaml_node_t *node;
	yaml_node_item_t *item;
	guint64 delay;

	if (ui_id == 0)
		return TRUE;
	if (yaml_document_get_node(document, ui_id)->type != YAML_MAPPING_NODE)
		return FALSE;
	value_id = config_yaml_member(document, ui_id, "keymap");
	if (value_id != 0)
	{
		node = yaml_document_get_node(document, value_id);
		if (node->type != YAML_SCALAR_NODE ||
		    !g_strv_contains(profiles, (const gchar *)node->data.scalar.value))
			return FALSE;
	}
	value_id = config_yaml_member(document, ui_id, "which-key-delay");
	if (value_id != 0)
	{
		node = yaml_document_get_node(document, value_id);
		if (node->type != YAML_SCALAR_NODE ||
		    !g_ascii_string_to_unsigned((const gchar *)node->data.scalar.value, 10, 0,
		                                CONFIG_WHICH_KEY_DELAY_MAX, &delay, NULL))
			return FALSE;
	}
	value_id = config_yaml_member(document, ui_id, "bindings");
	if (value_id == 0)
		return TRUE;
	node = yaml_document_get_node(document, value_id);
	if (node->type != YAML_SEQUENCE_NODE)
		return FALSE;
	for (item = node->data.sequence.items.start; item < node->data.sequence.items.top; item++)
	{
		g_autoptr(GError) error = NULL;
		yaml_node_t *line = yaml_document_get_node(document, *item);

		if (line->type != YAML_SCALAR_NODE)
			return FALSE;
		if (!ai_keymap_binding_is_valid((const gchar *)line->data.scalar.value, &error))
		{
			/* the file is refused as a whole; say which line did it */
			g_message("ui.bindings: %s", error->message);
			return FALSE;
		}
	}
	return TRUE;
}

/* Validate all scopes before either loading or rewriting any of their values. */
static gboolean
config_yaml_validate(yaml_document_t *document)
{
	const gchar *apps[] = {NULL, "ai", "ai-tui", "ai-gui", "ai-call"};
	yaml_node_t *node;
	gint apps_id;
	guint i;
	g_autofree guint8 *state = g_new0(guint8, document->nodes.top - document->nodes.start + 1);

	if (!config_yaml_acyclic(document, 1, state, 0))
		return FALSE;
	for (node = document->nodes.start; node < document->nodes.top; node++)
	{
		yaml_node_pair_t *pair;
		g_autoptr(GHashTable) keys = NULL;

		/* Escaped NULs are legal YAML but cannot round-trip through C strings. */
		if (node->type == YAML_SCALAR_NODE &&
		    memchr(node->data.scalar.value, '\0', node->data.scalar.length) != NULL)
			return FALSE;
		if (node->type != YAML_MAPPING_NODE)
			continue;
		keys = g_hash_table_new(g_str_hash, g_str_equal);
		for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
		{
			yaml_node_t *key = yaml_document_get_node(document, pair->key);
			if (key->type != YAML_SCALAR_NODE ||
			    !g_hash_table_add(keys, key->data.scalar.value))
				return FALSE;
		}
	}
    {
        gint voice_id = config_yaml_member(document, 1, "voice");
        if (voice_id != 0) {
            yaml_node_pair_t *pair;
            yaml_node_t *voice = yaml_document_get_node(document, voice_id);
            if (voice->type != YAML_MAPPING_NODE) return FALSE;
            for (pair = voice->data.mapping.pairs.start; pair < voice->data.mapping.pairs.top; pair++)
                if (yaml_document_get_node(document, pair->value)->type != YAML_SCALAR_NODE) return FALSE;
        }
    }
	apps_id = config_yaml_member(document, 1, "apps");
	if (apps_id != 0 && yaml_document_get_node(document, apps_id)->type != YAML_MAPPING_NODE)
		return FALSE;
	if (!config_yaml_validate_updates(document))
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(apps); i++)
	{
		gint app_id = apps[i] == NULL ? 1 : config_yaml_member(document, apps_id, apps[i]);
		gint value_id;

		if (app_id == 0)
			continue;
		if (yaml_document_get_node(document, app_id)->type != YAML_MAPPING_NODE)
			return FALSE;
		if (!config_yaml_validate_ui(document, app_id))
			return FALSE;
		value_id = config_yaml_member(document, app_id, "default_provider");
		if (value_id != 0)
		{
			node = yaml_document_get_node(document, value_id);
			if (node->type != YAML_SCALAR_NODE ||
			    config_parse_provider((const gchar *)node->data.scalar.value) == (AiProviderType)-1)
				return FALSE;
		}
		value_id = config_yaml_member(document, app_id, "open-dashboard-on-load");
		if (value_id != 0)
		{
			node = yaml_document_get_node(document, value_id);
			if (node->type != YAML_SCALAR_NODE ||
			    (g_strcmp0((const gchar *)node->data.scalar.value, "true") != 0 &&
			     g_strcmp0((const gchar *)node->data.scalar.value, "false") != 0)) return FALSE;
		}
		value_id = config_yaml_member(document, app_id, "default_model");
		if (value_id != 0 && yaml_document_get_node(document, value_id)->type != YAML_SCALAR_NODE)
			return FALSE;
	}
	return TRUE;
}

/*
 * Default base URLs for each provider.
 * These are used when no custom URL is configured.
 */
#define CLAUDE_BASE_URL "https://api.anthropic.com"
#define OPENAI_BASE_URL "https://api.openai.com"
#define GEMINI_BASE_URL "https://generativelanguage.googleapis.com"
#define GROK_BASE_URL   "https://api.x.ai"
#define OLLAMA_BASE_URL "http://localhost:11434"

/*
 * Environment variable names for API keys and configuration.
 * Primary env vars are checked first, then alternatives.
 */
#define ANTHROPIC_API_KEY_ENV "ANTHROPIC_API_KEY"
#define CLAUDE_API_KEY_ENV    "CLAUDE_API_KEY"       /* Alternative for Claude */
#define OPENAI_API_KEY_ENV    "OPENAI_API_KEY"
#define OPENAI_BASE_URL_ENV   "OPENAI_BASE_URL"
#define CLAUDE_BASE_URL_ENV   "ANTHROPIC_BASE_URL"
#define GEMINI_BASE_URL_ENV   "GEMINI_BASE_URL"
#define GROK_BASE_URL_ENV     "XAI_BASE_URL"
#define GEMINI_API_KEY_ENV    "GEMINI_API_KEY"
#define XAI_API_KEY_ENV       "XAI_API_KEY"
#define GROK_API_KEY_ENV      "GROK_API_KEY"         /* Alternative for Grok */
#define OLLAMA_API_KEY_ENV    "OLLAMA_API_KEY"       /* Optional Ollama auth */
#define OLLAMA_HOST_ENV       "OLLAMA_HOST"

/* Environment variables for default provider/model selection.
 * These override config file values but are overridden by programmatic set_*(). */
#define AI_GLIB_DEFAULT_PROVIDER_ENV "AI_GLIB_DEFAULT_PROVIDER"
#define AI_GLIB_DEFAULT_MODEL_ENV    "AI_GLIB_DEFAULT_MODEL"

/* One scope's ui: section. What it does not say is NULL, or -1. */
typedef struct
{
	gchar  *keymap;
	gchar **bindings;
	gint    which_key_delay;
} ConfigUi;

/*
 * Private data structure for AiConfig.
 * Stores API keys, base URLs, and other configuration options.
 */
struct _AiConfig
{
    GObject parent_instance;

    /* API keys for each provider (overrides env vars) */
    gchar *claude_api_key;
    gchar *compatible_api_key;
    gchar *openai_api_key;
    gchar *gemini_api_key;
    gchar *grok_api_key;
    gchar *ollama_api_key;   /* Optional - Ollama may require auth in some setups */

    /*
     * Custom base URLs (override the defaults).
     *
     * Every provider gets one, not just the two whose vendors advertise
     * compatible gateways: pointing a client at a local address is how a
     * caller inspects what ai-glib actually sends, routes through a
     * corporate proxy, or stands a provider up against a mock in tests.
     * Leaving them hardcoded made those providers untestable offline.
     */
    gchar *claude_base_url;
    gchar *compatible_base_url;
    gchar *openai_base_url;
    gchar *gemini_base_url;
    gchar *grok_base_url;
    gchar *ollama_base_url;

    /* Request settings */
    guint timeout_seconds;
    guint max_retries;

    /* Default provider and model from config file */
    AiProviderType default_provider;
    gboolean       default_provider_set;       /* TRUE if set from file */
    gboolean       default_provider_programmatic; /* TRUE if set via set_default_provider() */
    gchar         *default_model;
    gboolean       default_model_programmatic;  /* TRUE if set via set_default_model() */
	AiProviderType app_providers[G_N_ELEMENTS(AI_CONFIG_APPS)];
	gchar *app_models[G_N_ELEMENTS(AI_CONFIG_APPS)];
	gboolean app_dashboards[G_N_ELEMENTS(AI_CONFIG_APPS)];

	/* ui: -- the shared section, and each application's over it. */
	ConfigUi ui;
	ConfigUi app_ui[G_N_ELEMENTS(AI_CONFIG_APPS)];

	/* updates: -- read by the self-updater in ai, ai-tui and ai-gui. */
	gboolean update_check;
	guint    update_interval;
	gchar   *update_upstream;
	gchar   *update_source_dir;
	gboolean update_run_tests;

	gchar *voice_values[4];
	gboolean voice_explicit[4];

	/*
	 * Set by ai_config_new_empty(): no file was read and no environment
	 * variable is consulted, so every value is either the caller's or a
	 * built-in default.  A host that owns its own configuration (and its
	 * own secret store) uses this so an exported OPENAI_API_KEY or a
	 * stray ~/.config/ai-glib/config.yaml cannot route its data somewhere
	 * it did not choose.
	 */
	gboolean hermetic;
};

G_DEFINE_TYPE(AiConfig, ai_config, G_TYPE_OBJECT)

/*
 * Property IDs for GObject properties.
 */
enum
{
    PROP_0,
    PROP_TIMEOUT,
    PROP_MAX_RETRIES,
    PROP_OPEN_DASHBOARD_ON_LOAD,
    PROP_UPDATE_CHECK,
    PROP_UPDATE_INTERVAL,
    PROP_UPDATE_UPSTREAM,
    PROP_UPDATE_SOURCE_DIR,
    PROP_UPDATE_RUN_TESTS,
    PROP_KEYMAP,
    PROP_BINDINGS,
    PROP_WHICH_KEY_DELAY,
    PROP_VOICE_STT_URL,
    PROP_VOICE_TTS_URL,
    PROP_VOICE_LIVEKIT_URL,
    PROP_VOICE_IDENTITY_FILE,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];
static const gchar *voice_keys[] = {"stt_url", "tts_url", "livekit_url", "identity_file"};
static const gchar *voice_env[] = {"AI_VOICE_STT_URL", "AI_VOICE_TTS_URL", "AI_VOICE_LIVEKIT_URL", "AI_VOICE_IDENTITY_FILE"};
static const gchar *voice_props[] = {"voice-stt-url", "voice-tts-url", "voice-livekit-url", "voice-identity-file"};
static const gchar *voice_defaults[] = {"ws://localhost:8001/stt/stream", "http://localhost:8089/synthesize/stream", "ws://localhost:7880", NULL};

/* Singleton instance for get_default() */
static AiConfig *default_config = NULL;

/*
 * config_env:
 * @self: the config asking
 * @name: the environment variable
 *
 * g_getenv(), except that a hermetic config (ai_config_new_empty()) sees an
 * empty environment.  Every environment read in this file goes through here
 * so the rule cannot be missed by one getter.
 *
 * Returns: (transfer none) (nullable): the value, or %NULL
 */
static const gchar *
config_env(
    AiConfig    *self,
    const gchar *name
){
    if (self->hermetic)
        return NULL;
    return g_getenv(name);
}

/*
 * ai_config_finalize:
 *
 * Releases all memory owned by the AiConfig instance.
 */
static void
config_ui_clear(ConfigUi *ui)
{
	g_clear_pointer(&ui->keymap, g_free);
	g_clear_pointer(&ui->bindings, g_strfreev);
	ui->which_key_delay = -1;
}

static void
ai_config_finalize(GObject *object)
{
    AiConfig *self = AI_CONFIG(object);

    g_clear_pointer(&self->claude_api_key, g_free);
    g_clear_pointer(&self->compatible_api_key, g_free);
    g_clear_pointer(&self->compatible_base_url, g_free);
    g_clear_pointer(&self->openai_api_key, g_free);
    g_clear_pointer(&self->gemini_api_key, g_free);
    g_clear_pointer(&self->grok_api_key, g_free);
    g_clear_pointer(&self->ollama_api_key, g_free);
    g_clear_pointer(&self->claude_base_url, g_free);
    g_clear_pointer(&self->openai_base_url, g_free);
    g_clear_pointer(&self->gemini_base_url, g_free);
    g_clear_pointer(&self->grok_base_url, g_free);
    g_clear_pointer(&self->ollama_base_url, g_free);
    g_clear_pointer(&self->default_model, g_free);
	g_clear_pointer(&self->update_upstream, g_free);
	g_clear_pointer(&self->update_source_dir, g_free);
	{ guint v; for (v = 0; v < G_N_ELEMENTS(self->voice_values); v++) g_free(self->voice_values[v]); }
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(self->app_models); i++)
			g_clear_pointer(&self->app_models[i], g_free);
		config_ui_clear(&self->ui);
		for (i = 0; i < G_N_ELEMENTS(self->app_ui); i++)
			config_ui_clear(&self->app_ui[i]);
	}

    G_OBJECT_CLASS(ai_config_parent_class)->finalize(object);
}

static void
ai_config_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiConfig *self = AI_CONFIG(object);

    if (prop_id >= PROP_VOICE_STT_URL && prop_id <= PROP_VOICE_IDENTITY_FILE) {
        guint i = prop_id - PROP_VOICE_STT_URL;
        const gchar *env = config_env(self, voice_env[i]);
        g_value_set_string(value, self->voice_explicit[i] ? self->voice_values[i] :
                           env != NULL && *env != '\0' ? env :
                           self->voice_values[i] != NULL ? self->voice_values[i] : voice_defaults[i]);
        return;
    }
    switch (prop_id)
    {
        case PROP_OPEN_DASHBOARD_ON_LOAD:
            /*
             * The property is ai-tui's slot, not a fourth answer.
             *
             * The preference is per application -- ai-tui and ai-gui each
             * have a dashboard and each may want a different default -- but
             * this property predates the second one and is documented as
             * ai-tui's. Keeping it as an alias for that slot means a host
             * reading it back still sees what it set.
             */
            g_value_set_boolean(value,
                self->app_dashboards[config_app_index("ai-tui")]);
            break;
        case PROP_TIMEOUT:
            g_value_set_uint(value, self->timeout_seconds);
            break;
        case PROP_UPDATE_CHECK:
            g_value_set_boolean(value, self->update_check);
            break;
        case PROP_UPDATE_INTERVAL:
            g_value_set_uint(value, self->update_interval);
            break;
        case PROP_UPDATE_UPSTREAM:
            g_value_set_string(value, self->update_upstream);
            break;
        case PROP_UPDATE_SOURCE_DIR:
            g_value_set_string(value, self->update_source_dir);
            break;
        case PROP_UPDATE_RUN_TESTS:
            g_value_set_boolean(value, self->update_run_tests);
            break;
        case PROP_KEYMAP:
            g_value_set_string(value, ai_config_get_keymap(self, NULL));
            break;
        case PROP_BINDINGS:
            g_value_take_boxed(value, ai_config_dup_bindings(self, NULL));
            break;
        case PROP_WHICH_KEY_DELAY:
            g_value_set_uint(value, ai_config_get_which_key_delay(self, NULL));
            break;
        case PROP_MAX_RETRIES:
            g_value_set_uint(value, self->max_retries);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_config_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiConfig *self = AI_CONFIG(object);

    if (prop_id >= PROP_VOICE_STT_URL && prop_id <= PROP_VOICE_IDENTITY_FILE) {
        guint i = prop_id - PROP_VOICE_STT_URL;
        g_free(self->voice_values[i]);
        self->voice_values[i] = g_value_dup_string(value);
        self->voice_explicit[i] = TRUE;
        return;
    }
    switch (prop_id)
    {
        case PROP_OPEN_DASHBOARD_ON_LOAD:
            self->app_dashboards[config_app_index("ai-tui")] =
                g_value_get_boolean(value);
            break;
        case PROP_TIMEOUT:
            self->timeout_seconds = g_value_get_uint(value);
            break;
        case PROP_UPDATE_CHECK:
            self->update_check = g_value_get_boolean(value);
            break;
        case PROP_UPDATE_INTERVAL:
            self->update_interval = g_value_get_uint(value);
            break;
        case PROP_UPDATE_UPSTREAM:
            g_free(self->update_upstream);
            self->update_upstream = g_value_dup_string(value);
            break;
        case PROP_UPDATE_SOURCE_DIR:
            g_free(self->update_source_dir);
            self->update_source_dir = g_value_dup_string(value);
            break;
        case PROP_UPDATE_RUN_TESTS:
            self->update_run_tests = g_value_get_boolean(value);
            break;
        case PROP_KEYMAP:
            g_free(self->ui.keymap);
            self->ui.keymap = g_strdup(ai_keymap_profile_to_string(
                ai_keymap_profile_from_string(g_value_get_string(value))));
            break;
        case PROP_BINDINGS:
            g_strfreev(self->ui.bindings);
            self->ui.bindings = g_value_dup_boxed(value);
            break;
        case PROP_WHICH_KEY_DELAY:
            self->ui.which_key_delay = (gint)g_value_get_uint(value);
            break;
        case PROP_MAX_RETRIES:
            self->max_retries = g_value_get_uint(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_config_class_init(AiConfigClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_config_finalize;
    object_class->get_property = ai_config_get_property;
    object_class->set_property = ai_config_set_property;

    /**
     * AiConfig:timeout:
     *
     * The timeout in seconds for API requests.
     */
    properties[PROP_TIMEOUT] =
        g_param_spec_uint("timeout",
                          "Timeout",
                          "Timeout in seconds for API requests",
                          0, G_MAXUINT, AI_CONFIG_DEFAULT_TIMEOUT,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:max-retries:
     *
     * The maximum number of retry attempts for failed requests.
     */
    properties[PROP_MAX_RETRIES] =
        g_param_spec_uint("max-retries",
                          "Max Retries",
                          "Maximum number of retry attempts",
                          0, G_MAXUINT, AI_CONFIG_DEFAULT_MAX_RETRIES,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:open-dashboard-on-load:
     *
     * Open the ai-tui project dashboard on an otherwise bare interactive launch.
     * Explicit prompts, continuation and native launch modes take precedence.
     */
    properties[PROP_OPEN_DASHBOARD_ON_LOAD] = g_param_spec_boolean(
        "open-dashboard-on-load", "Open dashboard on load", "Start ai-tui on its dashboard",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-check:
     *
     * Whether ai-tui and ai-gui check for a newer ai-glib in the background
     * (`updates.check`). Off unless the config says true: an immutable
     * install must not fetch or announce updates on its own. `ai --setup`
     * writes the key. `AI_GLIB_NO_UPDATE_CHECK` forces it off even then.
     * An explicit `ai --check-update` or `/update` still runs.
     */
    properties[PROP_UPDATE_CHECK] = g_param_spec_boolean(
        "update-check", "Update check", "Check for updates in the background",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-interval:
     *
     * Seconds between fetches of the upstream branch (`updates.interval`).
     * Values under five minutes are treated as five minutes.
     */
    properties[PROP_UPDATE_INTERVAL] = g_param_spec_uint(
        "update-interval", "Update interval", "Seconds between update fetches",
        0, G_MAXUINT, AI_UPDATE_DEFAULT_INTERVAL_S,
        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-upstream:
     *
     * `REMOTE/BRANCH` to update from (`updates.upstream`). %NULL means the
     * checkout's own upstream, else `origin/master`.
     */
    properties[PROP_UPDATE_UPSTREAM] = g_param_spec_string(
        "update-upstream", "Update upstream", "REMOTE/BRANCH to update from",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-source-dir:
     *
     * The checkout to update from (`updates.source-dir`), overriding the
     * directory the binary was built in. `AI_GLIB_SOURCE_DIR` wins over it.
     */
    properties[PROP_UPDATE_SOURCE_DIR] = g_param_spec_string(
        "update-source-dir", "Update source directory", "Checkout to update from",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-run-tests:
     *
     * Run `make test` before installing an update (`updates.run-tests`).
     * A failure installs nothing.
     */
    properties[PROP_UPDATE_RUN_TESTS] = g_param_spec_boolean(
        "update-run-tests", "Run tests on update", "Run make test before installing",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:keymap:
     *
     * The style of keys in every application (`ui.keymap`): `none`, `doom`,
     * `emacs` or `vim`. Anything else set here is `none`. An application's
     * own is ai_config_get_keymap().
     *
     * Since: 0.32.0
     */
    properties[PROP_KEYMAP] = g_param_spec_string(
        "keymap", "Keymap", "The style of keys: none, doom, emacs or vim",
        "none", G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:bindings:
     *
     * The user's own keys in every application (`ui.bindings`), as
     * ai_keymap_bind_from_string() takes them: "C-c t = next-theme".
     *
     * Since: 0.32.0
     */
    properties[PROP_BINDINGS] = g_param_spec_boxed(
        "bindings", "Bindings", "The user's own keys, SEQUENCE = ACTION",
        G_TYPE_STRV, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:which-key-delay:
     *
     * Milliseconds a half-typed key sequence waits before the keys that
     * may follow are listed (`ui.which-key-delay`).
     *
     * Since: 0.32.0
     */
    properties[PROP_WHICH_KEY_DELAY] = g_param_spec_uint(
        "which-key-delay", "Which-key delay", "Milliseconds before the keys that may follow are listed",
        0, CONFIG_WHICH_KEY_DELAY_MAX, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    {
        guint i;
        for (i = 0; i < 4; i++)
            properties[PROP_VOICE_STT_URL + i] = g_param_spec_string(voice_props[i], voice_props[i],
                "Voice setting; environment overrides YAML", voice_defaults[i], G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    }
    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_config_init(AiConfig *self)
{
    self->timeout_seconds = AI_CONFIG_DEFAULT_TIMEOUT;
    self->max_retries = AI_CONFIG_DEFAULT_MAX_RETRIES;
	self->update_check = FALSE;
	self->update_interval = AI_UPDATE_DEFAULT_INTERVAL_S;
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(self->app_providers); i++)
			self->app_providers[i] = AI_PROVIDER_CLAUDE;
		self->ui.which_key_delay = -1;
		for (i = 0; i < G_N_ELEMENTS(self->app_ui); i++)
			self->app_ui[i].which_key_delay = -1;
	}
}

/* Forward declaration for use in ai_config_new */
static void ai_config_load_files(AiConfig *self);

/**
 * ai_config_new:
 *
 * Creates a new #AiConfig instance with default settings.
 * Configuration files are loaded from the standard fallback chain:
 * /usr/share/ai-glib/config.yaml, /etc/ai-glib/config.yaml,
 * ~/.config/ai-glib/config.yaml (each overrides the previous).
 * Environment variables override file values at access time.
 *
 * Returns: (transfer full): a new #AiConfig
 */
AiConfig *
ai_config_new(void)
{
    g_autoptr(AiConfig) self = g_object_new(AI_TYPE_CONFIG, NULL);

    /* Load config files (lowest to highest priority) */
    ai_config_load_files(self);

    return (AiConfig *)g_steal_pointer(&self);
}

/**
 * ai_config_new_empty:
 *
 * Creates a hermetic #AiConfig: no configuration file is read, and no
 * environment variable is ever consulted -- not for API keys, base URLs,
 * the default provider or model, nor the voice endpoints.  Every value is
 * the built-in default until the caller sets it.
 *
 * Use this when the host application owns the configuration, for example
 * an application that keeps API keys in its own secret store and must not
 * pick up an exported `OPENAI_API_KEY` or an `OLLAMA_HOST` pointing at
 * another machine.
 *
 * |[<!-- language="C" -->
 * g_autoptr(AiConfig) config = ai_config_new_empty();
 *
 * ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, "http://localhost:11434");
 * ]|
 *
 * Returns: (transfer full): a new hermetic #AiConfig
 *
 * Since: 0.19.0
 */
AiConfig *
ai_config_new_empty(void)
{
    AiConfig *self;

    self = g_object_new(AI_TYPE_CONFIG, NULL);
    self->hermetic = TRUE;
    return self;
}

/**
 * ai_config_is_hermetic:
 * @self: an #AiConfig
 *
 * Whether @self was made by ai_config_new_empty(), and so reads neither
 * files nor the environment.
 *
 * Returns: %TRUE for a hermetic config
 *
 * Since: 0.19.0
 */
gboolean
ai_config_is_hermetic(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
    return self->hermetic;
}

/**
 * ai_config_get_default:
 *
 * Gets the default shared #AiConfig instance.
 * This is a singleton that persists for the lifetime of the application.
 * The returned reference should not be freed.
 *
 * Returns: (transfer none): the default #AiConfig
 */
AiConfig *
ai_config_get_default(void)
{
    if (g_once_init_enter(&default_config))
    {
        AiConfig *config = ai_config_new();
        g_once_init_leave(&default_config, config);
    }

    return default_config;
}

/**
 * ai_config_get_api_key:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to get the key for
 *
 * Gets the API key for the specified provider.
 * First checks for an explicitly set key, then falls back to environment
 * variables. Environment variables checked (in order of precedence):
 * - Claude: ANTHROPIC_API_KEY, CLAUDE_API_KEY
 * - OpenAI: OPENAI_API_KEY
 * - Gemini: GEMINI_API_KEY
 * - Grok: XAI_API_KEY, GROK_API_KEY
 * - Ollama: OLLAMA_API_KEY (optional)
 *
 * Returns: (transfer none) (nullable): the API key, or %NULL if not set
 */
const gchar *
ai_config_get_api_key(
    AiConfig       *self,
    AiProviderType  provider
){
    const gchar *key = NULL;
    const gchar *env_key = NULL;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    /* Check for explicitly set key first, then env vars with fallbacks */
    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            key = self->claude_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            /* Check primary env var, then alternative */
            env_key = config_env(self, ANTHROPIC_API_KEY_ENV);
            if (env_key != NULL && env_key[0] != '\0')
            {
                return env_key;
            }
            return config_env(self, CLAUDE_API_KEY_ENV);

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            return self->compatible_api_key != NULL ? self->compatible_api_key :
                   config_env(self, "OPENAI_COMPATIBLE_API_KEY");
        case AI_PROVIDER_OPENAI:
            key = self->openai_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, OPENAI_API_KEY_ENV);

        case AI_PROVIDER_GEMINI:
            key = self->gemini_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, GEMINI_API_KEY_ENV);

        case AI_PROVIDER_GROK:
            key = self->grok_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            /* Check primary env var, then alternative */
            env_key = config_env(self, XAI_API_KEY_ENV);
            if (env_key != NULL && env_key[0] != '\0')
            {
                return env_key;
            }
            return config_env(self, GROK_API_KEY_ENV);

        case AI_PROVIDER_OLLAMA:
            /* Ollama API key is optional but supported */
            key = self->ollama_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, OLLAMA_API_KEY_ENV);

        default:
            return NULL;
    }
}

/**
 * ai_config_set_api_key:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to set the key for
 * @api_key: (nullable): the API key to set, or %NULL to clear
 *
 * Sets the API key for the specified provider.
 * This overrides any environment variable setting.
 */
void
ai_config_set_api_key(
    AiConfig       *self,
    AiProviderType  provider,
    const gchar    *api_key
){
    gchar **target = NULL;

    g_return_if_fail(AI_IS_CONFIG(self));

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            target = &self->claude_api_key;
            break;
        case AI_PROVIDER_OPENAI_COMPATIBLE:
            target = &self->compatible_api_key;
            break;
        case AI_PROVIDER_OPENAI:
            target = &self->openai_api_key;
            break;
        case AI_PROVIDER_GEMINI:
            target = &self->gemini_api_key;
            break;
        case AI_PROVIDER_GROK:
            target = &self->grok_api_key;
            break;
        case AI_PROVIDER_OLLAMA:
            target = &self->ollama_api_key;
            break;
        default:
            return;
    }

    g_clear_pointer(target, g_free);
    *target = g_strdup(api_key);
}

/**
 * ai_config_get_base_url:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to get the URL for
 *
 * Gets the base URL for the specified provider.
 * Checks for explicit settings, then environment variables, then returns
 * the default URL.
 *
 * Returns: (transfer none) (nullable): the base URL; NULL if the
 *   OpenAI-compatible provider has no configured URL
 */
const gchar *
ai_config_get_base_url(
    AiConfig       *self,
    AiProviderType  provider
){
    const gchar *url = NULL;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            /* Explicit setting, then environment, then the default. */
            if (self->claude_base_url != NULL && self->claude_base_url[0] != '\0')
            {
                return self->claude_base_url;
            }
            url = config_env(self, CLAUDE_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return CLAUDE_BASE_URL;

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            return self->compatible_base_url != NULL ? self->compatible_base_url :
                   config_env(self, "OPENAI_COMPATIBLE_BASE_URL");
        case AI_PROVIDER_OPENAI:
            /* Check explicit setting first */
            if (self->openai_base_url != NULL && self->openai_base_url[0] != '\0')
            {
                return self->openai_base_url;
            }
            /* Check environment variable */
            url = config_env(self, OPENAI_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return OPENAI_BASE_URL;

        case AI_PROVIDER_GEMINI:
            if (self->gemini_base_url != NULL && self->gemini_base_url[0] != '\0')
            {
                return self->gemini_base_url;
            }
            url = config_env(self, GEMINI_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return GEMINI_BASE_URL;

        case AI_PROVIDER_GROK:
            if (self->grok_base_url != NULL && self->grok_base_url[0] != '\0')
            {
                return self->grok_base_url;
            }
            url = config_env(self, GROK_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return GROK_BASE_URL;

        case AI_PROVIDER_OLLAMA:
            /* Check explicit setting first */
            if (self->ollama_base_url != NULL && self->ollama_base_url[0] != '\0')
            {
                return self->ollama_base_url;
            }
            /* Check environment variable */
            url = config_env(self, OLLAMA_HOST_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return OLLAMA_BASE_URL;

        default:
            return NULL;
    }
}

/**
 * ai_config_set_base_url:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to set the URL for
 * @base_url: (nullable): the base URL to set, or %NULL to use default
 *
 * Sets the base URL for the specified provider, overriding both the
 * environment variable and the built-in default.
 *
 * Supported for every HTTP provider.  Pointing a client at a local
 * address is how a caller inspects the requests ai-glib actually sends,
 * routes through a proxy or a compatible gateway, or stands a provider up
 * against a mock server in tests.
 *
 * The CLI-backed providers spawn a subprocess rather than making HTTP
 * requests, so this does nothing for them.
 */
void
ai_config_set_base_url(
    AiConfig       *self,
    AiProviderType  provider,
    const gchar    *base_url
){
    g_return_if_fail(AI_IS_CONFIG(self));

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            g_clear_pointer(&self->claude_base_url, g_free);
            self->claude_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            g_free(self->compatible_base_url);
            self->compatible_base_url = g_strdup(base_url);
            break;
        case AI_PROVIDER_OPENAI:
            g_clear_pointer(&self->openai_base_url, g_free);
            self->openai_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_GEMINI:
            g_clear_pointer(&self->gemini_base_url, g_free);
            self->gemini_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_GROK:
            g_clear_pointer(&self->grok_base_url, g_free);
            self->grok_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_OLLAMA:
            g_clear_pointer(&self->ollama_base_url, g_free);
            self->ollama_base_url = g_strdup(base_url);
            break;

        default:
            /* CLI providers spawn a subprocess and have no base URL. */
            break;
    }
}

/**
 * ai_config_get_timeout:
 * @self: an #AiConfig
 *
 * Gets the timeout in seconds for API requests.
 *
 * Returns: the timeout in seconds
 */
guint
ai_config_get_timeout(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), AI_CONFIG_DEFAULT_TIMEOUT);

    return self->timeout_seconds;
}

/**
 * ai_config_set_timeout:
 * @self: an #AiConfig
 * @timeout_seconds: the timeout in seconds
 *
 * Sets the timeout for API requests.
 */
void
ai_config_set_timeout(
    AiConfig *self,
    guint     timeout_seconds
){
    g_return_if_fail(AI_IS_CONFIG(self));

    self->timeout_seconds = timeout_seconds;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TIMEOUT]);
}

/**
 * ai_config_get_max_retries:
 * @self: an #AiConfig
 *
 * Gets the maximum number of retry attempts for failed requests.
 *
 * Returns: the maximum retry count
 */
guint
ai_config_get_max_retries(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), AI_CONFIG_DEFAULT_MAX_RETRIES);

    return self->max_retries;
}

/**
 * ai_config_set_max_retries:
 * @self: an #AiConfig
 * @max_retries: the maximum retry count
 *
 * Sets the maximum number of retry attempts for failed requests.
 */
void
ai_config_set_max_retries(
    AiConfig *self,
    guint     max_retries
){
    g_return_if_fail(AI_IS_CONFIG(self));

    self->max_retries = max_retries;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_RETRIES]);
}

/**
 * ai_config_validate:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to validate for
 * @error: (out) (optional): return location for a #GError
 *
 * Validates that the configuration is complete for the specified provider.
 * Checks that required settings (like API keys) are present.
 *
 * Note: Ollama does not require an API key, so validation always passes
 * for that provider. However, if OLLAMA_API_KEY is set, it will be used
 * for authentication with Ollama instances that require it.
 *
 * Returns: %TRUE if the configuration is valid, %FALSE otherwise
 */
gboolean
ai_config_validate(
    AiConfig        *self,
    AiProviderType   provider,
    GError         **error
){
    const gchar *api_key;
    const gchar *provider_name;

    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);

    /* Local and compatible servers may not require authentication. */
    if (provider == AI_PROVIDER_OLLAMA || provider == AI_PROVIDER_OPENAI_COMPATIBLE)
    {
        return TRUE;
    }

    api_key = ai_config_get_api_key(self, provider);
    provider_name = ai_provider_type_to_string(provider);

    if (api_key == NULL || api_key[0] == '\0')
    {
        g_set_error(error,
                    AI_ERROR,
                    AI_ERROR_INVALID_API_KEY,
                    "No API key configured for provider '%s'",
                    provider_name);
        return FALSE;
    }

    return TRUE;
}

/*
 * ai_config_apply_provider_mapping:
 * @self: an #AiConfig
 * @provider: the provider type to apply settings for
 * @provider_map: the YAML mapping for this provider's settings
 *
 * Extracts api_key and base_url from a provider's YAML mapping
 * and applies them to the config. Only sets values that are present
 * in the mapping — missing keys are silently skipped.
 */
static void
ai_config_apply_provider_mapping(
    AiConfig       *self,
    AiProviderType  provider,
    YamlMapping    *provider_map
){
    const gchar *val;

    /* Apply api_key if present */
    if (yaml_mapping_has_member(provider_map, "api_key"))
    {
        val = yaml_mapping_get_string_member(provider_map, "api_key");
        if (val != NULL && val[0] != '\0')
        {
            ai_config_set_api_key(self, provider, val);
        }
    }

    /* Apply base_url if present */
    if (yaml_mapping_has_member(provider_map, "base_url"))
    {
        val = yaml_mapping_get_string_member(provider_map, "base_url");
        if (val != NULL && val[0] != '\0')
        {
            ai_config_set_base_url(self, provider, val);
        }
    }
}

/*
 * Provider name to AiProviderType mapping table.
 * Used when parsing the "providers" section of config files.
 */
static const struct {
    const gchar    *name;
    AiProviderType  type;
} provider_name_map[] = {
    { "claude",      AI_PROVIDER_CLAUDE },
    { "openai",      AI_PROVIDER_OPENAI },
    { "openai-compatible", AI_PROVIDER_OPENAI_COMPATIBLE },
    { "gemini",      AI_PROVIDER_GEMINI },
    { "grok",        AI_PROVIDER_GROK },
    { "ollama",      AI_PROVIDER_OLLAMA },
    { "claude_code", AI_PROVIDER_CLAUDE_CODE },
    { "opencode",    AI_PROVIDER_OPENCODE },
    { "grok_build",  AI_PROVIDER_GROK_BUILD },
    { "antigravity", AI_PROVIDER_ANTIGRAVITY },
    { "agy",         AI_PROVIDER_ANTIGRAVITY },
    { "codex_cli",   AI_PROVIDER_CODEX_CLI },
    { "codex-cli",   AI_PROVIDER_CODEX_CLI },
    { "codex",       AI_PROVIDER_CODEX_CLI },
    { "cursor",      AI_PROVIDER_CURSOR },
    { "acp",         AI_PROVIDER_ACP },
    { "acp_agent",   AI_PROVIDER_ACP },
    { NULL,          0 }
};

/* Reads a scope's ui: section, which the validator has passed, over @ui. */
static void
config_yaml_load_ui(yaml_document_t *document, gint scope, ConfigUi *ui)
{
	gint ui_id = config_yaml_member(document, scope, "ui");
	gint value_id;

	value_id = config_yaml_member(document, ui_id, "keymap");
	if (value_id != 0)
	{
		g_free(ui->keymap);
		ui->keymap = g_strdup((const gchar *)yaml_document_get_node(document, value_id)->data.scalar.value);
	}
	value_id = config_yaml_member(document, ui_id, "which-key-delay");
	if (value_id != 0)
		ui->which_key_delay = (gint)g_ascii_strtoull(
			(const gchar *)yaml_document_get_node(document, value_id)->data.scalar.value, NULL, 10);
	value_id = config_yaml_member(document, ui_id, "bindings");
	if (value_id != 0)
	{
		yaml_node_t *list = yaml_document_get_node(document, value_id);
		GPtrArray *lines = g_ptr_array_new();
		yaml_node_item_t *item;

		for (item = list->data.sequence.items.start; item < list->data.sequence.items.top; item++)
			g_ptr_array_add(lines, g_strdup(
				(const gchar *)yaml_document_get_node(document, *item)->data.scalar.value));
		g_ptr_array_add(lines, NULL);
		g_strfreev(ui->bindings);
		ui->bindings = (gchar **)g_ptr_array_free(lines, FALSE);
	}
}

/**
 * ai_config_load_from_file:
 * @self: an #AiConfig
 * @path: path to a YAML config file
 * @error: (out) (optional): return location for a #GError
 *
 * Loads configuration from a YAML file. Values from the file are
 * applied to the config, overriding any previously loaded file values.
 * Programmatic set calls and environment variables still take priority
 * (env vars are checked at access time in the getter functions).
 * Empty or YAML null models clear the scoped file default; quoted `null`
 * remains a literal model name. Scalars containing embedded NULs, cyclic
 * aliases and nesting deeper than 128 edges are rejected.
 *
 * Returns: %TRUE on success, %FALSE on parse error
 */
gboolean
ai_config_load_from_file(
    AiConfig     *self,
    const gchar  *path,
    GError      **error
){
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(yaml_document_t) document = NULL;
    g_autofree gchar *contents = NULL;
    gsize length;
    yaml_node_pair_t *pair;
    const gchar *provider_value = NULL;
    const gchar *model_value = NULL;
    gboolean has_provider = FALSE;
    gboolean has_model = FALSE;
    YamlNode              *root;
    YamlMapping           *root_map;
    const gchar           *str_val;
    guint                  i;

    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /* Check if file exists before attempting to parse */
    if (!g_file_test(path, G_FILE_TEST_EXISTS))
    {
        g_set_error(error,
                    G_FILE_ERROR,
                    G_FILE_ERROR_NOENT,
                    "Config file not found: %s", path);
        return FALSE;
    }

    parser = yaml_parser_new();

    if (!g_file_get_contents(path, &contents, &length, error))
        return FALSE;
    document = config_yaml_parse(contents, length, error);
    if (document == NULL)
        return FALSE;
    /* Read defaults losslessly, including an explicitly quoted empty model. */
    for (pair = yaml_document_get_root_node(document)->data.mapping.pairs.start;
         pair < yaml_document_get_root_node(document)->data.mapping.pairs.top; pair++)
    {
        yaml_node_t *key = yaml_document_get_node(document, pair->key);
        yaml_node_t *value = yaml_document_get_node(document, pair->value);

        if (key->type != YAML_SCALAR_NODE)
            continue;
        if (g_str_equal((const gchar *)key->data.scalar.value, "default_provider"))
        {
            has_provider = TRUE;
            provider_value = value->type == YAML_SCALAR_NODE ? (const gchar *)value->data.scalar.value : NULL;
        }
        if (g_str_equal((const gchar *)key->data.scalar.value, "default_model"))
        {
            has_model = TRUE;
            model_value = config_yaml_model(value);
        }
    }
    if (!yaml_parser_load_from_data(parser, contents, length, error))
    {
        return FALSE;
    }

    root = yaml_parser_get_root(parser);
    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
    {
        g_set_error(error,
                    G_FILE_ERROR,
                    G_FILE_ERROR_FAILED,
                    "Config file root must be a YAML mapping: %s", path);
        return FALSE;
    }

    root_map = yaml_node_get_mapping(root);

	config_yaml_load_ui(document, 1, &self->ui);

	/* App overlays are independent of both library fields and environment values. */
	for (i = 0; i < G_N_ELEMENTS(self->app_providers); i++)
	{
		gint apps_id = config_yaml_member(document, 1, "apps");
		gint app_id = config_yaml_member(document, apps_id, AI_CONFIG_APPS[i]);
		gint value_id = config_yaml_member(document, app_id, "default_provider");
		yaml_node_t *value;

		if (value_id != 0)
		{
			value = yaml_document_get_node(document, value_id);
			self->app_providers[i] = config_parse_provider((const gchar *)value->data.scalar.value);
		}
		{
			/*
			 * Read for every app rather than only ai-tui's index.
			 *
			 * Hardcoding the index meant apps.ai-gui.open-dashboard-on-load
			 * validated -- the validator checks the key under any app -- and
			 * was then silently discarded, which reads exactly like the
			 * preference not working rather than like a bug.
			 */
			gint dashboard_id = config_yaml_member(document, app_id, "open-dashboard-on-load");
			if (dashboard_id != 0)
				self->app_dashboards[i] = g_str_equal(
					(const gchar *)yaml_document_get_node(document, dashboard_id)->data.scalar.value, "true");
		}
		config_yaml_load_ui(document, app_id, &self->app_ui[i]);
		value_id = config_yaml_member(document, app_id, "default_model");
		if (value_id != 0)
		{
			value = yaml_document_get_node(document, value_id);
			str_val = config_yaml_model(value);
			g_clear_pointer(&self->app_models[i], g_free);
			if (str_val[0] != '\0')
				self->app_models[i] = g_strdup(str_val);
		}
	}

	/* updates: already validated, so each value is the right shape. */
	{
		gint updates_id = config_yaml_member(document, 1, "updates");
		gint value_id;

		value_id = config_yaml_member(document, updates_id, "check");
		if (value_id != 0)
			self->update_check = g_str_equal(
				(const gchar *)yaml_document_get_node(document, value_id)->data.scalar.value, "true");
		value_id = config_yaml_member(document, updates_id, "run-tests");
		if (value_id != 0)
			self->update_run_tests = g_str_equal(
				(const gchar *)yaml_document_get_node(document, value_id)->data.scalar.value, "true");
		value_id = config_yaml_member(document, updates_id, "interval");
		if (value_id != 0)
			self->update_interval = (guint)g_ascii_strtoull(
				(const gchar *)yaml_document_get_node(document, value_id)->data.scalar.value, NULL, 10);
		value_id = config_yaml_member(document, updates_id, "upstream");
		if (value_id != 0)
		{
			str_val = config_yaml_model(yaml_document_get_node(document, value_id));
			g_free(self->update_upstream);
			self->update_upstream = str_val[0] != '\0' ? g_strdup(str_val) : NULL;
		}
		value_id = config_yaml_member(document, updates_id, "source-dir");
		if (value_id != 0)
		{
			str_val = config_yaml_model(yaml_document_get_node(document, value_id));
			g_free(self->update_source_dir);
			self->update_source_dir = str_val[0] != '\0' ? g_strdup(str_val) : NULL;
		}
	}

    {
        gint voice = config_yaml_member(document, 1, "voice");
        for (i = 0; i < 4; i++) {
            gint entry = config_yaml_member(document, voice, voice_keys[i]);
            if (entry != 0 && !self->voice_explicit[i]) {
                yaml_node_t *node = yaml_document_get_node(document, entry);
                if (node->type != YAML_SCALAR_NODE) {
                    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "voice.%s must be a string", voice_keys[i]);
                    return FALSE;
                }
                g_free(self->voice_values[i]);
                self->voice_values[i] = g_strdup((const gchar *)node->data.scalar.value);
            }
        }
    }

    /* default_provider */
    if (has_provider)
    {
        self->default_provider = config_parse_provider(provider_value);
        self->default_provider_set = TRUE;
    }

    /* default_model */
    if (has_model)
    {
        str_val = model_value;
        if (str_val != NULL)
        {
            g_clear_pointer(&self->default_model, g_free);
            self->default_model = str_val[0] != '\0' ? g_strdup(str_val) : NULL;
        }
    }

    /* timeout */
    if (yaml_mapping_has_member(root_map, "timeout"))
    {
        self->timeout_seconds = (guint)yaml_mapping_get_int_member(
            root_map, "timeout");
    }

    /* max_retries */
    if (yaml_mapping_has_member(root_map, "max_retries"))
    {
        self->max_retries = (guint)yaml_mapping_get_int_member(
            root_map, "max_retries");
    }

    /* providers section — per-provider api_key and base_url */
    if (yaml_mapping_has_member(root_map, "providers"))
    {
        YamlNode    *providers_node;
        YamlMapping *providers_map;

        providers_node = yaml_mapping_get_member(root_map, "providers");
        if (providers_node != NULL &&
            yaml_node_get_node_type(providers_node) == YAML_NODE_MAPPING)
        {
            providers_map = yaml_node_get_mapping(providers_node);

            for (i = 0; provider_name_map[i].name != NULL; i++)
            {
                if (yaml_mapping_has_member(providers_map,
                                            provider_name_map[i].name))
                {
                    YamlMapping *pmap;

                    pmap = yaml_mapping_get_mapping_member(
                        providers_map, provider_name_map[i].name);
                    if (pmap != NULL)
                    {
                        ai_config_apply_provider_mapping(
                            self, provider_name_map[i].type, pmap);
                    }
                }
            }
        }
    }

    return TRUE;
}

/*
 * ai_config_load_files:
 * @self: an #AiConfig
 *
 * Loads config files from the standard fallback chain.
 * Files are loaded in order from lowest to highest priority:
 * 1. /usr/share/ai-glib/config.yaml (distro/image defaults)
 * 2. /etc/ai-glib/config.yaml (system admin overrides)
 * 3. ~/.config/ai-glib/config.yaml (user preferences)
 *
 * Each file overlays the previous — later files override earlier ones.
 * Missing files are silently skipped (not an error).
 */
static void
ai_config_load_files(AiConfig *self)
{
    const gchar *paths[3];
    g_autofree gchar *user_path = NULL;
    guint i;

    user_path = g_build_filename(
        g_get_user_config_dir(), "ai-glib", AI_CONFIG_FILENAME, NULL);

    paths[0] = AI_CONFIG_SYSTEM_DIR "/" AI_CONFIG_FILENAME;
    paths[1] = AI_CONFIG_ADMIN_DIR "/" AI_CONFIG_FILENAME;
    paths[2] = user_path;

    for (i = 0; i < G_N_ELEMENTS(paths); i++)
    {
        if (g_file_test(paths[i], G_FILE_TEST_EXISTS))
        {
			g_autoptr(GError) error = NULL;

			if (!ai_config_load_from_file(self, paths[i], &error))
				g_debug("Ignoring config file %s: %s", paths[i], error->message);
        }
    }
}

/**
 * ai_config_get_default_provider:
 * @self: an #AiConfig
 *
 * Gets the default provider type. Priority order:
 * 1. Programmatic — value set via ai_config_set_default_provider()
 * 2. Environment — `AI_GLIB_DEFAULT_PROVIDER` env var
 * 3. Config file — `default_provider` key from YAML
 * 4. Built-in default — %AI_PROVIDER_CLAUDE
 *
 * Returns: the default #AiProviderType, or -1 if the effective environment
 *   override is not a recognized provider name
 */
AiProviderType
ai_config_get_default_provider(AiConfig *self)
{
    const gchar *env_val;

    g_return_val_if_fail(AI_IS_CONFIG(self), AI_PROVIDER_CLAUDE);

    /* 1. Programmatic override takes highest priority */
    if (self->default_provider_programmatic)
    {
        return self->default_provider;
    }

    /* 2. Environment variable overrides config file */
    env_val = config_env(self, AI_GLIB_DEFAULT_PROVIDER_ENV);
    if (env_val != NULL && env_val[0] != '\0')
    {
        return config_parse_provider(env_val);
    }

    /* 3. Config file value */
    if (self->default_provider_set)
    {
        return self->default_provider;
    }

    /* 4. Built-in default */
    return AI_PROVIDER_CLAUDE;
}

/**
 * ai_config_set_default_provider:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to use as default
 *
 * Sets the default provider type programmatically. This takes the
 * highest priority, overriding both environment variables and
 * config file values.
 */
void
ai_config_set_default_provider(
    AiConfig       *self,
    AiProviderType  provider
){
    g_return_if_fail(AI_IS_CONFIG(self));

    self->default_provider = provider;
    self->default_provider_set = TRUE;
    self->default_provider_programmatic = TRUE;
}

/**
 * ai_config_get_default_model:
 * @self: an #AiConfig
 *
 * Gets the default model name. Priority order:
 * 1. Programmatic — value set via ai_config_set_default_model()
 * 2. Environment — `AI_GLIB_DEFAULT_MODEL` env var
 * 3. Config file — `default_model` key from YAML
 * 4. Built-in default — %NULL
 *
 * Returns: (transfer none) (nullable): the default model name
 */
const gchar *
ai_config_get_default_model(AiConfig *self)
{
    const gchar *env_val;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    /* 1. Programmatic override takes highest priority */
    if (self->default_model_programmatic)
    {
        return self->default_model;
    }

    /* 2. Environment variable overrides config file */
    env_val = config_env(self, AI_GLIB_DEFAULT_MODEL_ENV);
    if (env_val != NULL && env_val[0] != '\0')
    {
        return env_val;
    }

    /* 3. Config file value (may be NULL) */
    return self->default_model;
}

/**
 * ai_config_set_default_model:
 * @self: an #AiConfig
 * @model: (nullable): the model name to use as default
 *
 * Sets the default model name programmatically. This takes the
 * highest priority, overriding both environment variables and
 * config file values.
 */
void
ai_config_set_default_model(
    AiConfig    *self,
    const gchar *model
){
    g_return_if_fail(AI_IS_CONFIG(self));

    g_clear_pointer(&self->default_model, g_free);
    self->default_model = g_strdup(model);
    self->default_model_programmatic = TRUE;
}

/**
 * ai_config_get_app_provider:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.default_provider, never library or environment defaults.
 *
 * Returns: the app provider, or %AI_PROVIDER_CLAUDE when absent
 */
AiProviderType
ai_config_get_app_provider(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), AI_PROVIDER_CLAUDE);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, AI_PROVIDER_CLAUDE);
	return self->app_providers[index];
}

/**
 * ai_config_get_app_model:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.default_model, never library or environment defaults.
 *
 * Returns: (transfer none) (nullable): the saved app model, or %NULL for native defaults
 */
const gchar *
ai_config_get_app_model(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, NULL);
	return self->app_models[index];
}

/**
 * ai_config_get_app_dashboard:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.open-dashboard-on-load.
 *
 * Returns: whether @app should open on its dashboard, %FALSE when absent
 */
gboolean
ai_config_get_app_dashboard(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, FALSE);
	return self->app_dashboards[index];
}

/* Copy each mapping on the edited path so YAML aliases outside it stay unchanged. */
static gint
config_yaml_copy_mapping(yaml_document_t *document, gint parent, const gchar *name)
{
	gint old_id = config_yaml_member(document, parent, name);
	gint new_id = yaml_document_add_mapping(document, (const yaml_char_t *)YAML_MAP_TAG,
	                                        YAML_BLOCK_MAPPING_STYLE);
	yaml_node_t *node;
	yaml_node_pair_t *pair;

	if (old_id != 0)
	{
		node = yaml_document_get_node(document, old_id);
		for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
			yaml_document_append_mapping_pair(document, new_id, pair->key, pair->value);
	}
	node = yaml_document_get_node(document, parent);
	for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
	{
		yaml_node_t *key = yaml_document_get_node(document, pair->key);
		if (g_str_equal((const gchar *)key->data.scalar.value, name))
		{
			pair->value = new_id;
			return new_id;
		}
	}
	old_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
	                                  (const yaml_char_t *)name, -1, YAML_PLAIN_SCALAR_STYLE);
	yaml_document_append_mapping_pair(document, parent, old_id, new_id);
	return new_id;
}

/* Replace or append one plain scalar. The old node stays in the document. */
static void
config_yaml_set_plain(
	yaml_document_t *document,
	gint             mapping_id,
	const gchar     *key,
	const gchar     *value
){
	gint value_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
		(const yaml_char_t *)value, -1, YAML_PLAIN_SCALAR_STYLE);
	yaml_node_t *root = yaml_document_get_node(document, mapping_id);
	yaml_node_pair_t *pair;
	gboolean found = FALSE;

	for (pair = root->data.mapping.pairs.start; pair < root->data.mapping.pairs.top; pair++)
	{
		yaml_node_t *existing = yaml_document_get_node(document, pair->key);

		if (existing->type == YAML_SCALAR_NODE &&
		    g_str_equal((const gchar *)existing->data.scalar.value, key))
		{
			pair->value = value_id;
			found = TRUE;
		}
	}
	if (!found)
	{
		gint key_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
			(const yaml_char_t *)key, -1, YAML_PLAIN_SCALAR_STYLE);

		yaml_document_append_mapping_pair(document, mapping_id, key_id, value_id);
	}
}

/*
 * Replace the user config with @document. dump consumes the document
 * contents; once dump has been attempted the struct is freed and
 * *@document is NULL, so the caller's g_autoptr does not delete it again.
 */
static gboolean
config_yaml_store_user(yaml_document_t **document, GError **error)
{
	g_autoptr(GString) output = g_string_new(NULL);
	g_autoptr(GFile) file = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *path = NULL;
	yaml_emitter_t emitter;
	gboolean emitted;

	g_return_val_if_fail(document != NULL && *document != NULL, FALSE);

	if (!yaml_emitter_initialize(&emitter))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "Cannot initialize YAML emitter");
		return FALSE;
	}
	yaml_emitter_set_output(&emitter, config_yaml_output, output);
	/* dump consumes the document contents even on failure, not its allocation. */
	emitted = yaml_emitter_open(&emitter);
	if (emitted)
	{
		emitted = yaml_emitter_dump(&emitter, *document);
		g_free(*document);
		*document = NULL;
	}
	if (emitted)
		emitted = yaml_emitter_close(&emitter);
	if (!emitted)
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Cannot emit config YAML: %s",
		            emitter.problem != NULL ? emitter.problem : "emitter failure");
	yaml_emitter_delete(&emitter);
	if (!emitted)
		return FALSE;
	directory = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	path = g_build_filename(directory, AI_CONFIG_FILENAME, NULL);
	if (g_mkdir_with_parents(directory, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "Cannot create config directory %s: %s", directory, g_strerror(errno));
		return FALSE;
	}
	/* Replace the inode, not its contents: old permissive modes must not survive. */
	file = g_file_new_for_path(path);
	return g_file_replace_contents(file, output->str, output->len, NULL, FALSE,
	                               G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION,
	                               NULL, NULL, error);
}

/**
 * ai_config_save_defaults:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for library defaults
 * @provider: the provider to save
 * @model: (nullable): model name, or %NULL for the provider's native default
 * @error: (out) (optional): return location for a #GError
 *
 * Updates only default_provider and default_model in
 * `$XDG_CONFIG_HOME/ai-glib/config.yaml` (using GLib's user config directory).
 * With @app, only the apps.@app mapping is updated; %NULL updates the existing
 * top-level library keys. These scopes never inherit from one another.
 * Unrelated YAML data is retained, though formatting may change. Existing
 * malformed, multi-document or non-mapping YAML is rejected without writing.
 * A missing parent directory is created with mode 0700; existing directory
 * permissions are unchanged. The file is atomically replaced with mode 0600.
 * A %NULL model is stored as an empty string to mask lower-priority file models.
 * Invalid UTF-8 model names are rejected with a configuration error.
 * On success, the scoped defaults are updated on @self. Library saves set
 * programmatic overrides; app saves leave library values untouched.
 * On failure, @self is unchanged.
 *
 * Returns: %TRUE on success, %FALSE on validation or I/O failure
 */
gboolean
ai_config_save_defaults(
	AiConfig       *self,
	const gchar    *app,
	AiProviderType  provider,
	const gchar    *model,
	GError        **error
){
	g_autoptr(yaml_document_t) document = NULL;
	g_autoptr(GError) read_error = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *saved_model = g_strdup(model != NULL ? model : "");
	yaml_node_pair_t *pair;
	yaml_node_t *root;
	const gchar *keys[] = {"default_provider", "default_model"};
	const gchar *values[2];
	guint i;
	const gchar *name;
	gsize length;
	gint mapping_id = 1;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	if (model != NULL && !g_utf8_validate(model, -1, NULL))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "Model must be valid UTF-8");
		return FALSE;
	}
	if (app != NULL && config_app_index(app) < 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Unknown app '%s'", app);
		return FALSE;
	}
	name = ai_provider_type_to_string(provider);
	if (g_str_equal(name, "unknown"))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Unknown provider type %d", (gint)provider);
		return FALSE;
	}
	directory = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	path = g_build_filename(directory, AI_CONFIG_FILENAME, NULL);
	if (!g_file_get_contents(path, &contents, &length, &read_error))
	{
		if (!g_error_matches(read_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
		{
			g_propagate_error(error, (GError *)g_steal_pointer(&read_error));
			return FALSE;
		}
		contents = g_strdup("{}\n");
		length = 3;
	}
	document = config_yaml_parse(contents, length, error);
	if (document == NULL)
		return FALSE;
	if (app != NULL)
	{
		mapping_id = config_yaml_copy_mapping(document, 1, "apps");
		mapping_id = config_yaml_copy_mapping(document, mapping_id, app);
	}
	values[0] = name;
	values[1] = saved_model;
	for (i = 0; i < G_N_ELEMENTS(keys); i++)
	{
		gint value_id;
		gboolean found = FALSE;

		/* New nodes avoid mutating unrelated aliases of an old default value. */
		value_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
			(const yaml_char_t *)values[i], -1, YAML_DOUBLE_QUOTED_SCALAR_STYLE);
		root = yaml_document_get_node(document, mapping_id);
		for (pair = root->data.mapping.pairs.start; pair < root->data.mapping.pairs.top; pair++)
		{
			yaml_node_t *key = yaml_document_get_node(document, pair->key);
			if (key->type == YAML_SCALAR_NODE &&
			    g_str_equal((const gchar *)key->data.scalar.value, keys[i]))
			{
				pair->value = value_id;
				found = TRUE;
			}
		}
		if (!found)
		{
			gint key_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
				(const yaml_char_t *)keys[i], -1, YAML_PLAIN_SCALAR_STYLE);
			yaml_document_append_mapping_pair(document, mapping_id, key_id, value_id);
		}
	}
	if (!config_yaml_store_user(&document, error))
		return FALSE;
	if (app == NULL)
	{
		ai_config_set_default_provider(self, provider);
		ai_config_set_default_model(self, saved_model[0] != '\0' ? saved_model : NULL);
	}
	else
	{
		i = (guint)config_app_index(app);
		self->app_providers[i] = provider;
		g_free(self->app_models[i]);
		self->app_models[i] = saved_model[0] != '\0' ? g_strdup(saved_model) : NULL;
	}
	return TRUE;
}

/**
 * ai_config_save_update_check:
 * @self: an #AiConfig
 * @enabled: whether ai-tui and ai-gui should check for updates in the background
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `updates.check` in `$XDG_CONFIG_HOME/ai-glib/config.yaml`.
 * Background checks stay off until this is true. Other keys, including the
 * rest of `updates:`, are kept. A missing file is created. A malformed file
 * is rejected and left untouched. The file is replaced atomically with mode
 * 0600, and the parent directory is created with mode 0700 when missing.
 * On success, #AiConfig:update-check on @self matches @enabled. On failure,
 * @self is unchanged.
 *
 * Returns: %TRUE on success, %FALSE on validation or I/O failure
 */
gboolean
ai_config_save_update_check(
	AiConfig  *self,
	gboolean   enabled,
	GError   **error
){
	g_autoptr(yaml_document_t) document = NULL;
	g_autoptr(GError) read_error = NULL;
	g_autofree gchar *directory = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	gsize length;
	gint mapping_id;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);

	directory = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	path = g_build_filename(directory, AI_CONFIG_FILENAME, NULL);
	if (!g_file_get_contents(path, &contents, &length, &read_error))
	{
		if (!g_error_matches(read_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
		{
			g_propagate_error(error, (GError *)g_steal_pointer(&read_error));
			return FALSE;
		}
		contents = g_strdup("{}\n");
		length = 3;
	}
	document = config_yaml_parse(contents, length, error);
	if (document == NULL)
		return FALSE;
	mapping_id = config_yaml_copy_mapping(document, 1, "updates");
	config_yaml_set_plain(document, mapping_id, "check", enabled ? "true" : "false");
	if (!config_yaml_store_user(&document, error))
		return FALSE;
	self->update_check = enabled;
	return TRUE;
}

/* @app's own ui: section, or NULL for none: @app is NULL or unknown. */
static ConfigUi *
config_app_ui(AiConfig *self, const gchar *app)
{
	gint index = config_app_index(app);

	return index >= 0 ? &self->app_ui[index] : NULL;
}

/**
 * ai_config_get_keymap:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * The style of keys: `apps.@app.ui.keymap`, else `ui.keymap`. Unlike the
 * provider and the model, keys are one person's habit wherever they type,
 * so an application has the shared one unless it says otherwise.
 *
 * Returns: (transfer none): `none`, `doom`, `emacs` or `vim`; `none` when
 *   nothing says
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_keymap(AiConfig *self, const gchar *app)
{
	const ConfigUi *own;

	g_return_val_if_fail(AI_IS_CONFIG(self), "none");
	own = config_app_ui(self, app);
	if (own != NULL && own->keymap != NULL)
		return own->keymap;
	return self->ui.keymap != NULL ? self->ui.keymap : "none";
}

/**
 * ai_config_dup_bindings:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the ones every application shares
 *
 * The user's own keys: `ui.bindings`, and after them `apps.@app.ui.bindings`,
 * so that an application's win (ai_keymap_set_user_bindings()).
 *
 * Returns: (transfer full) (array zero-terminated=1): the entries
 *
 * Since: 0.32.0
 */
gchar **
ai_config_dup_bindings(AiConfig *self, const gchar *app)
{
	const ConfigUi *own;
	GPtrArray *lines;
	guint i;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	own = config_app_ui(self, app);
	lines = g_ptr_array_new();
	for (i = 0; self->ui.bindings != NULL && self->ui.bindings[i] != NULL; i++)
		g_ptr_array_add(lines, g_strdup(self->ui.bindings[i]));
	for (i = 0; own != NULL && own->bindings != NULL && own->bindings[i] != NULL; i++)
		g_ptr_array_add(lines, g_strdup(own->bindings[i]));
	g_ptr_array_add(lines, NULL);
	return (gchar **)g_ptr_array_free(lines, FALSE);
}

/**
 * ai_config_get_which_key_delay:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * `apps.@app.ui.which-key-delay`, else `ui.which-key-delay`.
 *
 * Returns: milliseconds (#AiMinibuffer:which-key-delay); 0 when nothing
 *   says
 *
 * Since: 0.32.0
 */
guint
ai_config_get_which_key_delay(AiConfig *self, const gchar *app)
{
	const ConfigUi *own;

	g_return_val_if_fail(AI_IS_CONFIG(self), 0);
	own = config_app_ui(self, app);
	if (own != NULL && own->which_key_delay >= 0)
		return (guint)own->which_key_delay;
	return (guint)MAX(self->ui.which_key_delay, 0);
}

/*
 * Reads the user's file for an edit of a ui: section, a missing one as
 * empty, and returns the document with *@ui_id at the section of @app
 * (NULL: the shared one), which is made when it is not there.
 */
static yaml_document_t *
config_yaml_edit_ui(const gchar *app, gint *ui_id, GError **error)
{
	g_autoptr(yaml_document_t) document = NULL;
	g_autoptr(GError) read_error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	gsize length;
	gint scope = 1;

	if (app != NULL && config_app_index(app) < 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Unknown app '%s'", app);
		return NULL;
	}
	path = g_build_filename(g_get_user_config_dir(), "ai-glib", AI_CONFIG_FILENAME, NULL);
	if (!g_file_get_contents(path, &contents, &length, &read_error))
	{
		if (!g_error_matches(read_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
		{
			g_propagate_error(error, (GError *)g_steal_pointer(&read_error));
			return NULL;
		}
		contents = g_strdup("{}\n");
		length = 3;
	}
	document = config_yaml_parse(contents, length, error);
	if (document == NULL)
		return NULL;
	if (app != NULL)
	{
		scope = config_yaml_copy_mapping(document, 1, "apps");
		scope = config_yaml_copy_mapping(document, scope, app);
	}
	*ui_id = config_yaml_copy_mapping(document, scope, "ui");
	return (yaml_document_t *)g_steal_pointer(&document);
}

/**
 * ai_config_save_keymap:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   every application
 * @keymap: `none`, `doom`, `emacs` or `vim`
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `ui.keymap` (or `apps.@app.ui.keymap`) in the user's
 * `config.yaml`. Everything else in the file is kept, but comments and
 * formatting are not, as for ai_config_save_defaults(). A malformed file
 * is left untouched. It blocks on the disk: call it off the main loop, or
 * where that does not matter.
 *
 * Returns: %TRUE on success; @self then has the new value
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_keymap(
	AiConfig     *self,
	const gchar  *app,
	const gchar  *keymap,
	GError      **error
){
	g_autoptr(yaml_document_t) document = NULL;
	ConfigUi *ui;
	gint ui_id = 0;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(keymap != NULL, FALSE);
	if (!g_str_equal(keymap, ai_keymap_profile_to_string(ai_keymap_profile_from_string(keymap))))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Unknown keymap '%s': none, doom, emacs or vim", keymap);
		return FALSE;
	}
	document = config_yaml_edit_ui(app, &ui_id, error);
	if (document == NULL)
		return FALSE;
	config_yaml_set_plain(document, ui_id, "keymap", keymap);
	if (!config_yaml_store_user(&document, error))
		return FALSE;
	ui = app != NULL ? config_app_ui(self, app) : &self->ui;
	g_free(ui->keymap);
	ui->keymap = g_strdup(keymap);
	return TRUE;
}

/**
 * ai_config_save_bindings:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   every application
 * @bindings: (nullable) (array zero-terminated=1): the entries of that
 *   section, all of them: "C-c t = next-theme"
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `ui.bindings` (or `apps.@app.ui.bindings`), as
 * ai_config_save_keymap() does. An entry that is not a binding is refused
 * and nothing is written.
 *
 * Returns: %TRUE on success; @self then has the new entries
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_bindings(
	AiConfig             *self,
	const gchar          *app,
	const gchar * const  *bindings,
	GError              **error
){
	g_autoptr(yaml_document_t) document = NULL;
	g_auto(GStrv) lines = NULL;
	yaml_node_t *node;
	yaml_node_pair_t *pair;
	ConfigUi *ui;
	gint ui_id = 0;
	gint list_id;
	guint i;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	lines = bindings != NULL ? g_strdupv((gchar **)bindings) : g_new0(gchar *, 1);
	for (i = 0; lines[i] != NULL; i++)
	{
		if (!ai_keymap_binding_is_valid(lines[i], error))
			return FALSE;
	}
	document = config_yaml_edit_ui(app, &ui_id, error);
	if (document == NULL)
		return FALSE;
	list_id = yaml_document_add_sequence(document, (const yaml_char_t *)YAML_SEQ_TAG, YAML_BLOCK_SEQUENCE_STYLE);
	for (i = 0; lines[i] != NULL; i++)
	{
		/* quoted: ":" and "#" are keys here and syntax to YAML */
		gint item_id = yaml_document_add_scalar(document, (const yaml_char_t *)YAML_STR_TAG,
			(const yaml_char_t *)lines[i], -1, YAML_DOUBLE_QUOTED_SCALAR_STYLE);

		yaml_document_append_sequence_item(document, list_id, item_id);
	}
	/* put the key there, then point it at the list */
	config_yaml_set_plain(document, ui_id, "bindings", "");
	node = yaml_document_get_node(document, ui_id);
	for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
	{
		yaml_node_t *key = yaml_document_get_node(document, pair->key);

		if (g_str_equal((const gchar *)key->data.scalar.value, "bindings"))
			pair->value = list_id;
	}
	if (!config_yaml_store_user(&document, error))
		return FALSE;
	ui = app != NULL ? config_app_ui(self, app) : &self->ui;
	g_strfreev(ui->bindings);
	ui->bindings = (gchar **)g_steal_pointer(&lines);
	return TRUE;
}
