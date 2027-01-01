/*
 * ai-provider-factory.c - Construct a provider by type
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "convenience/ai-provider-factory.h"
#include "core/ai-error.h"
#include "providers/ai-claude-client.h"
#include "providers/ai-openai-client.h"
#include "providers/ai-openai-compatible-client.h"
#include "providers/ai-gemini-client.h"
#include "providers/ai-grok-client.h"
#include "providers/ai-ollama-client.h"
#include "providers/ai-claude-code-client.h"
#include "providers/ai-acp-client.h"
#include "providers/ai-acp-preset.h"
#include "providers/ai-claude-tmux-client.h"
#include "providers/ai-opencode-client.h"
#include "providers/ai-grok-build-client.h"
#include "providers/ai-antigravity-client.h"
#include "providers/ai-cursor-client.h"
#include "providers/ai-pi-client.h"
#include "providers/ai-codex-cli-client.h"
#include "providers/ai-typesafe-client.h"
#include "providers/ai-laya-client.h"

/*
 * Whether @name means one of the #AiProviderType values.
 *
 * ai_provider_type_from_string() answers CLAUDE for anything it does not
 * recognise, so an unknown name would silently become Claude. A caller who
 * asked for "gpt5" deserves to be told, not quietly redirected.
 */
static gboolean
name_is_type(const gchar *name, AiProviderType *out_type)
{
	*out_type = ai_provider_type_from_string(name);

	return *out_type != AI_PROVIDER_CLAUDE ||
	       g_ascii_strcasecmp(name, "claude") == 0 ||
	       g_ascii_strcasecmp(name, "anthropic") == 0;
}

/* The one spelling of a provider's or preset's name, or NULL. */
static gchar *
canonical_name(const gchar *name)
{
	g_autoptr(AiAcpPreset) preset = NULL;
	AiProviderType type;

	if (name_is_type(name, &type))
		return g_strdup(ai_provider_type_to_string(type));
	preset = ai_acp_presets_lookup(name);
	return preset != NULL ? g_strdup(ai_acp_preset_get_id(preset)) : NULL;
}

/**
 * ai_provider_factory_resolve_defaults:
 * @config: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for library defaults
 * @provider_name: (nullable): provider name, or %NULL to consult defaults
 * @model: (nullable): explicit model, or %NULL or `default` to consult defaults
 * @out_provider: (out): resolved provider
 * @out_model: (out) (transfer full) (nullable): resolved model, or %NULL for native defaults
 * @error: (out) (optional): return location for a #GError
 *
 * A missing or empty provider name consults legacy `AI_PROVIDER` first, then
 * the scoped default provider. Explicit `default` bypasses `AI_PROVIDER`.
 * App scopes never consult library defaults or `AI_GLIB_DEFAULT_*`; missing
 * app settings mean Claude with its native model. Library scope retains its
 * programmatic and `AI_GLIB_DEFAULT_*` environment precedence.
 * An explicit model wins; otherwise the configured model is used only when
 * the selected provider matches the configured provider. An empty configured
 * model or literal `default` means the provider's native default (%NULL).
 * Invalid provider names, including an effective `AI_GLIB_DEFAULT_PROVIDER`,
 * return a configuration error rather than silently selecting Claude.
 * Programmatic config overrides retain their priority over environment values.
 * An #AiAcpPreset has no type: choosing one, or having one configured, is an
 * error here, and ai_provider_factory_resolve_name() is what to call.
 * Outputs are initialized to -1 and %NULL on failure.
 *
 * Returns: %TRUE if selection succeeded, %FALSE on invalid configuration
 */
gboolean
ai_provider_factory_resolve_defaults(
	AiConfig       *config,
	const gchar    *app,
	const gchar    *provider_name,
	const gchar    *model,
	AiProviderType *out_provider,
	gchar         **out_model,
	GError        **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *resolved_model = NULL;
	AiProviderType type;

	g_return_val_if_fail(AI_IS_CONFIG(config), FALSE);
	g_return_val_if_fail(out_provider != NULL, FALSE);
	g_return_val_if_fail(out_model != NULL, FALSE);
	*out_provider = (AiProviderType)-1;
	*out_model = NULL;
	if (!ai_provider_factory_resolve_name(config, app, provider_name, model,
	                                      &name, &resolved_model, error))
		return FALSE;
	if (!name_is_type(name, &type))
	{
		/* As %AI_PROVIDER_ACP it would be an agent with no command. */
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "provider '%s' is a preset, and this program cannot start one yet", name);
		return FALSE;
	}
	*out_provider = type;
	*out_model = (gchar *)g_steal_pointer(&resolved_model);
	return TRUE;
}

/**
 * ai_provider_factory_new:
 * @type: which provider to build
 * @config: (nullable): configuration, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Builds a provider from an #AiProviderType.
 *
 * Returns a #GObject rather than an #AiProvider because the two client base
 * classes -- #AiClient for the HTTP providers, #AiCliClient for the CLI
 * wrappers -- share no ancestor beyond #GObject. A caller applies the knobs
 * it cares about by testing which one it got, exactly as `ai` and `ai-tui`
 * do:
 *
 * |[<!-- language="C" -->
 * if (AI_IS_CLIENT (provider))
 *     ai_client_set_model (AI_CLIENT (provider), model);
 * else if (AI_IS_CLI_CLIENT (provider))
 *     ai_cli_client_set_model (AI_CLI_CLIENT (provider), model);
 * ]|
 *
 * This lived as a static function inside bin/ai.c until a second front-end
 * needed it. It belongs in the library for the same reason: anything
 * driving ai-glib through bindings wants to name a provider and get one.
 *
 * Returns: (transfer full) (nullable): the provider, or %NULL on error
 */
GObject *
ai_provider_factory_new(
    AiProviderType   type,
    AiConfig        *config,
    GError         **error
){
    g_autoptr(AiConfig) owned_config = NULL;

    if (config == NULL)
    {
        owned_config = ai_config_new();
        config = owned_config;
    }

    switch (type)
    {
        case AI_PROVIDER_CLAUDE:
            return G_OBJECT(ai_claude_client_new_with_config(config));
        case AI_PROVIDER_OPENAI_COMPATIBLE:
            return G_OBJECT(ai_openai_compatible_client_new_with_config(config));
        case AI_PROVIDER_OPENAI:
            return G_OBJECT(ai_openai_client_new_with_config(config));
        case AI_PROVIDER_GEMINI:
            return G_OBJECT(ai_gemini_client_new_with_config(config));
        case AI_PROVIDER_GROK:
            return G_OBJECT(ai_grok_client_new_with_config(config));
        case AI_PROVIDER_OLLAMA:
            return G_OBJECT(ai_ollama_client_new_with_config(config));
        case AI_PROVIDER_CLAUDE_CODE:
            return G_OBJECT(ai_claude_code_client_new_with_config(config));
        case AI_PROVIDER_CLAUDE_TMUX:
            return G_OBJECT(ai_claude_tmux_client_new_with_config(config));
        case AI_PROVIDER_OPENCODE:
            return G_OBJECT(ai_opencode_client_new_with_config(config));
        case AI_PROVIDER_GROK_BUILD:
            return G_OBJECT(ai_grok_build_client_new_with_config(config));
        case AI_PROVIDER_ANTIGRAVITY:
            return G_OBJECT(ai_antigravity_client_new_with_config(config));
        case AI_PROVIDER_CODEX_CLI:
            return G_OBJECT(ai_codex_cli_client_new_with_config(config));
        case AI_PROVIDER_CURSOR:
            return G_OBJECT(ai_cursor_client_new_with_config(config));
        case AI_PROVIDER_ACP:
            return G_OBJECT(ai_acp_client_new_with_config(config));
        case AI_PROVIDER_PI:
            return G_OBJECT(ai_pi_client_new_with_config(config));
        default:
            break;
    }

    g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                "unknown provider type %d", (gint)type);

    return NULL;
}

/* The preset an AiAcpClient was built from, and the command it gave it. */
#define FACTORY_PRESET_KEY "ai-provider-factory-preset"
#define FACTORY_COMMAND_KEY "ai-provider-factory-command"

static GObject *
new_from_preset(
	AiAcpPreset *preset,
	const gchar *model,
	const gchar *effort,
	AiConfig    *config
){
	AiAcpClient *client = ai_acp_preset_create_client(preset, config, model, effort);

	g_object_set_data_full(G_OBJECT(client), FACTORY_PRESET_KEY,
	                       g_strdup(ai_acp_preset_get_id(preset)), g_free);
	g_object_set_data_full(G_OBJECT(client), FACTORY_COMMAND_KEY,
	                       g_strdup(ai_acp_client_get_command(client)), g_free);

	return G_OBJECT(client);
}

/**
 * ai_provider_factory_new_from_string:
 * @name: (nullable): a provider name, as ai_provider_type_from_string()
 *   spells it, or that of an #AiAcpPreset such as `copilot` or `kiro`
 * @config: (nullable): configuration, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Builds a provider from its name.  A preset becomes an #AiAcpClient that
 * runs the preset's command; ai_provider_factory_dup_name() gives the name
 * back.
 *
 * Returns: (transfer full) (nullable): the provider, or %NULL on error
 */
GObject *
ai_provider_factory_new_from_string(
    const gchar  *name,
    AiConfig     *config,
    GError      **error
){
    AiProviderType type;

    if (name == NULL || name[0] == '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                            "no provider named");
        return NULL;
    }

    if (!name_is_type(name, &type))
    {
        g_autoptr(AiAcpPreset) preset = ai_acp_presets_lookup(name);

        if (preset != NULL)
            return new_from_preset(preset, NULL, NULL, config);

        g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                    "unknown provider '%s'", name);
        return NULL;
    }

    return ai_provider_factory_new(type, config, error);
}

/**
 * ai_provider_factory_new_with_model:
 * @name: (nullable): a provider name, as for ai_provider_factory_new_from_string()
 * @model: (nullable): a model, or %NULL or `default` for the provider's own
 * @effort: (nullable): a reasoning effort, or %NULL for the provider's own
 * @config: (nullable): configuration, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Builds a provider with a model and effort already chosen, however it
 * takes them: a property of the client, or words on an ACP agent's command
 * line.  An effort a provider does not take is ignored, as it is by the
 * provider itself.
 *
 * Returns: (transfer full) (nullable): the provider, or %NULL on error
 *
 * Since: 0.32.0
 */
GObject *
ai_provider_factory_new_with_model(
	const gchar  *name,
	const gchar  *model,
	const gchar  *effort,
	AiConfig     *config,
	GError      **error
){
	g_autoptr(AiAcpPreset) preset = NULL;
	AiProviderType type;
	GObject *provider;

	if (name != NULL && name[0] != '\0' && !name_is_type(name, &type))
		preset = ai_acp_presets_lookup(name);
	if (preset != NULL)
		return new_from_preset(preset, model, effort, config);

	provider = ai_provider_factory_new_from_string(name, config, error);
	if (provider == NULL)
		return NULL;

	if (model != NULL && model[0] != '\0' && !g_str_equal(model, "default"))
	{
		if (AI_IS_CLIENT(provider))
			ai_client_set_model(AI_CLIENT(provider), model);
		else if (AI_IS_CLI_CLIENT(provider))
			ai_cli_client_set_model(AI_CLI_CLIENT(provider), model);
	}
	if (effort != NULL && effort[0] != '\0' &&
	    g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "effort-level") != NULL)
		g_object_set(provider, "effort-level", effort, NULL);

	return provider;
}

/**
 * ai_provider_factory_dup_name:
 * @provider: a provider
 *
 * The name ai_provider_factory_new_from_string() builds @provider's like
 * from: `copilot` for a client made from that preset, and otherwise its
 * #AiProviderType as a string.  This is what to store with a session --
 * never ai_provider_get_name(), which is for people.
 *
 * A preset's client whose command was changed since is no longer that
 * preset's, and is `acp`.
 *
 * Returns: (transfer full): the name
 *
 * Since: 0.32.0
 */
gchar *
ai_provider_factory_dup_name(GObject *provider)
{
	g_return_val_if_fail(AI_IS_PROVIDER(provider), NULL);

	if (AI_IS_ACP_CLIENT(provider))
	{
		const gchar *preset = g_object_get_data(provider, FACTORY_PRESET_KEY);
		const gchar *command = g_object_get_data(provider, FACTORY_COMMAND_KEY);

		if (preset != NULL &&
		    g_strcmp0(command, ai_acp_client_get_command(AI_ACP_CLIENT(provider))) == 0)
			return g_strdup(preset);
	}

	return g_strdup(ai_provider_type_to_string(
		ai_provider_get_provider_type(AI_PROVIDER(provider))));
}

/**
 * ai_provider_factory_list_names:
 *
 * Every name ai_provider_factory_new_from_string() accepts, each once and
 * without aliases: the #AiProviderType values, then the #AiAcpPreset ids.
 *
 * Returns: (transfer full) (element-type utf8): the names
 *
 * Since: 0.32.0
 */
GList *
ai_provider_factory_list_names(void)
{
	GEnumClass *types = g_type_class_ref(AI_TYPE_PROVIDER_TYPE);
	g_autolist(AiAcpPreset) presets = ai_acp_presets_list();
	GList *names = NULL;
	GList *item;
	guint i;

	for (i = 0; i < types->n_values; i++)
		names = g_list_prepend(names, g_strdup(
			ai_provider_type_to_string((AiProviderType)types->values[i].value)));
	for (item = presets; item != NULL; item = item->next)
		names = g_list_prepend(names, g_strdup(ai_acp_preset_get_id(item->data)));
	g_type_class_unref(types);

	return g_list_reverse(names);
}

/**
 * ai_provider_factory_resolve_name:
 * @config: an #AiConfig
 * @app: (nullable): as for ai_provider_factory_resolve_defaults()
 * @provider_name: (nullable): provider name, or %NULL to consult defaults
 * @model: (nullable): explicit model, or %NULL or `default` to consult defaults
 * @out_name: (out) (transfer full): the canonical provider name
 * @out_model: (out) (transfer full) (nullable): the model, or %NULL for the
 *   provider's own
 * @error: (out) (optional): return location for a #GError
 *
 * ai_provider_factory_resolve_defaults() for callers that work with names,
 * which is the only way to choose an #AiAcpPreset: those have no
 * #AiProviderType of their own.  `AI_PROVIDER` may name one too.
 *
 * Returns: %TRUE if selection succeeded, %FALSE on invalid configuration
 *
 * Since: 0.32.0
 */
gboolean
ai_provider_factory_resolve_name(
	AiConfig     *config,
	const gchar  *app,
	const gchar  *provider_name,
	const gchar  *model,
	gchar       **out_name,
	gchar       **out_model,
	GError      **error
){
	g_autofree gchar *configured = NULL;
	g_autofree gchar *selected = NULL;
	const gchar *resolved_model = model;

	g_return_val_if_fail(AI_IS_CONFIG(config), FALSE);
	g_return_val_if_fail(out_name != NULL, FALSE);
	g_return_val_if_fail(out_model != NULL, FALSE);
	*out_name = NULL;
	*out_model = NULL;
	if (app != NULL && !g_str_equal(app, "ai") && !g_str_equal(app, "ai-tui") &&
	    !g_str_equal(app, "ai-gui") && !g_str_equal(app, "ai-call"))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Unknown app '%s'", app);
		return FALSE;
	}
	configured = app != NULL ? ai_config_dup_app_provider_name(config, app) :
	                          ai_config_dup_default_provider_name(config);
	if (configured == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "Invalid configured default provider (check AI_GLIB_DEFAULT_PROVIDER)");
		return FALSE;
	}
	if (provider_name == NULL || provider_name[0] == '\0')
		provider_name = g_getenv("AI_PROVIDER");
	if (provider_name == NULL || provider_name[0] == '\0' || g_str_equal(provider_name, "default"))
		selected = g_strdup(configured);
	else
		selected = canonical_name(provider_name);
	if (selected == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "unknown provider '%s'", provider_name);
		return FALSE;
	}
	if (model == NULL || g_str_equal(model, "default"))
	{
		/* A configured model belongs to the configured provider. */
		resolved_model = NULL;
		if (g_str_equal(selected, configured))
			resolved_model = app != NULL ? ai_config_get_app_model(config, app) :
			                              ai_config_get_default_model(config);
		if (resolved_model != NULL &&
		    (resolved_model[0] == '\0' || g_str_equal(resolved_model, "default")))
			resolved_model = NULL;
	}
	*out_name = (gchar *)g_steal_pointer(&selected);
	*out_model = g_strdup(resolved_model);
	return TRUE;
}

/**
 * ai_provider_factory_new_decider:
 * @name: `typesafe`, `jev` (the same client), `ollama` or `laya`
 * @config: (nullable): configuration for Ollama, or %NULL for the default
 * @error: (out) (optional): return location for a #GError
 *
 * Builds a decision provider from its name. This is the one place that
 * knows `jev` is the TypeSafe client, so `ai decide`, `/decide` and
 * #AiBenchmark cannot disagree about it.
 *
 * Nothing here reads `LAYA_BASE_URL`: that variable belongs to the
 * frontends, exactly as before. TypeSafe reads its own `TYPESAFE_*`
 * variables in its constructor, and Ollama takes its host and key from
 * @config.
 *
 * Returns: (transfer full) (nullable): an object implementing #AiDecider,
 *   or %NULL on error
 */
GObject *
ai_provider_factory_new_decider(
    const gchar  *name,
    AiConfig     *config,
    GError      **error
){
    g_autoptr(AiConfig) owned_config = NULL;

    if (name == NULL)
        name = "";

    if (g_str_equal(name, "typesafe") || g_str_equal(name, "jev"))
        return G_OBJECT(ai_typesafe_client_new());

    if (g_str_equal(name, "laya"))
        return G_OBJECT(ai_laya_client_new());

    if (g_str_equal(name, "ollama"))
    {
        if (config == NULL)
        {
            owned_config = ai_config_new();
            config = owned_config;
        }
        return G_OBJECT(ai_ollama_client_new_with_config(config));
    }

    g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
                "unknown decision provider '%s' (typesafe, jev, ollama or laya)",
                name);
    return NULL;
}
