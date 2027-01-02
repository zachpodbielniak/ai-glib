/*
 * ai-opencode-client.c - OpenCode CLI client
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "providers/ai-opencode-client.h"
#include "providers/ai-opencode-client-internal.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-config-text-private.h"
#include "core/ai-subprocess-util.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-json-util.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"
#include <math.h>

/*
 * Private structure for AiOpenCodeClient.
 */
struct _AiOpenCodeClient
{
    AiCliClient parent_instance;

    gboolean skip_permissions;

    /*
     * The rest of `opencode run`. Each is emitted only when set, so an
     * unconfigured client builds the same short command it always did.
     */
    gchar   *agent;
    gchar   *title;
    gchar   *files;          /* CSV -> repeated --file */
    gchar   *attach;         /* URL of a running opencode server */
    gchar   *log_level;
	gchar *command;
	gchar *username;
	gchar *password;
	gchar *directory;
	gchar **file_paths;
    gint     port;           /* 0 means "unset" */
    gboolean share;
    gboolean continue_session;
    gboolean thinking;
    gboolean pure;
    gboolean print_logs;

    /* Cached tool-call summary from the last response, used for
     * the re-prompt fallback when the AI produces no text. */
    gchar *last_tool_summary;
    gchar *turn_system_prompt;
    gchar *saved_opencode_config;
    gboolean endpoint_config_active;
};

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_SKIP_PERMISSIONS,
    PROP_AGENT,
    PROP_TITLE,
    PROP_FILES,
    PROP_ATTACH,
    PROP_LOG_LEVEL,
    PROP_PORT,
    PROP_SHARE,
    PROP_CONTINUE_SESSION,
    PROP_THINKING,
    PROP_PURE,
    PROP_PRINT_LOGS,
	PROP_COMMAND,
	PROP_USERNAME,
	PROP_PASSWORD,
	PROP_DIRECTORY,
	PROP_FILE_PATHS,
    N_PROPS
};

static GParamSpec *oc_properties[N_PROPS];

/*
 * Interface implementations forward declarations.
 */
static void ai_opencode_client_provider_init(AiProviderInterface *iface);
static void ai_opencode_client_streamable_init(AiStreamableInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiOpenCodeClient, ai_opencode_client, AI_TYPE_CLI_CLIENT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER,
                                              ai_opencode_client_provider_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE,
                                              ai_opencode_client_streamable_init))

static void
ai_opencode_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(object);

    switch (prop_id)
    {
		case PROP_COMMAND: g_value_set_string(value, self->command); break;
		case PROP_USERNAME: g_value_set_string(value, self->username); break;
		case PROP_PASSWORD: g_value_set_string(value, self->password); break;
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_FILE_PATHS: g_value_set_boxed(value, self->file_paths); break;
        case PROP_SKIP_PERMISSIONS:
            g_value_set_boolean(value, self->skip_permissions);
            break;
        case PROP_AGENT:
            g_value_set_string(value, self->agent);
            break;
        case PROP_TITLE:
            g_value_set_string(value, self->title);
            break;
        case PROP_FILES:
            g_value_set_string(value, self->files);
            break;
        case PROP_ATTACH:
            g_value_set_string(value, self->attach);
            break;
        case PROP_LOG_LEVEL:
            g_value_set_string(value, self->log_level);
            break;
        case PROP_PORT:
            g_value_set_int(value, self->port);
            break;
        case PROP_SHARE:
            g_value_set_boolean(value, self->share);
            break;
        case PROP_CONTINUE_SESSION:
            g_value_set_boolean(value, self->continue_session);
            break;
        case PROP_THINKING:
            g_value_set_boolean(value, self->thinking);
            break;
        case PROP_PURE:
            g_value_set_boolean(value, self->pure);
            break;
        case PROP_PRINT_LOGS:
            g_value_set_boolean(value, self->print_logs);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_opencode_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(object);

    switch (prop_id)
    {
		case PROP_COMMAND:
			g_free(self->command);
			self->command = g_value_dup_string(value);
			break;
		case PROP_USERNAME:
			g_free(self->username);
			self->username = g_value_dup_string(value);
			break;
		case PROP_PASSWORD:
			g_free(self->password);
			self->password = g_value_dup_string(value);
			break;
		case PROP_DIRECTORY:
			g_free(self->directory);
			self->directory = g_value_dup_string(value);
			break;
		case PROP_FILE_PATHS:
			g_strfreev(self->file_paths);
			self->file_paths = g_value_dup_boxed(value);
			break;
        case PROP_SKIP_PERMISSIONS:
            self->skip_permissions = g_value_get_boolean(value);
            break;
        case PROP_AGENT:
            g_free(self->agent);
            self->agent = g_value_dup_string(value);
            break;
        case PROP_TITLE:
            g_free(self->title);
            self->title = g_value_dup_string(value);
            break;
        case PROP_FILES:
            g_free(self->files);
            self->files = g_value_dup_string(value);
            break;
        case PROP_ATTACH:
            g_free(self->attach);
            self->attach = g_value_dup_string(value);
            break;
        case PROP_LOG_LEVEL:
            g_free(self->log_level);
            self->log_level = g_value_dup_string(value);
            break;
        case PROP_PORT:
            self->port = g_value_get_int(value);
            break;
        case PROP_SHARE:
            self->share = g_value_get_boolean(value);
            break;
        case PROP_CONTINUE_SESSION:
            self->continue_session = g_value_get_boolean(value);
            break;
        case PROP_THINKING:
            self->thinking = g_value_get_boolean(value);
            break;
        case PROP_PURE:
            self->pure = g_value_get_boolean(value);
            break;
        case PROP_PRINT_LOGS:
            self->print_logs = g_value_get_boolean(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

/*
 * opencode_no_tools_config:
 * @agent: the agent name from argv
 *
 * The OPENCODE_CONFIG_CONTENT of a tools-off run: @agent, a primary
 * agent with `tools: {"*": false}` and `permission: {"*": "deny"}`, and
 * the same two at the top level.  The agent's rules are what decide: an
 * agent's permission rules are evaluated after the global ones, last
 * match wins, and opencode then sends the model no tool at all (checked
 * against opencode 1.18.30 with a loopback provider; a tool call the
 * model makes anyway is answered "unavailable tool").  The top-level
 * pair is belt and braces.
 *
 * Returns: (transfer full): the JSON
 */
static gchar *
opencode_no_tools_config(const gchar *agent)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) root = NULL;
    gint pass;

    json_builder_begin_object(builder);
    for (pass = 0; pass < 2; pass++)
    {
        /* pass 0: the top level; pass 1: inside agent.<name>. */
        if (pass == 1)
        {
            json_builder_set_member_name(builder, "agent");
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, agent);
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "mode");
            json_builder_add_string_value(builder, "primary");
        }
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "*");
        json_builder_add_boolean_value(builder, FALSE);
        json_builder_end_object(builder);
        json_builder_set_member_name(builder, "permission");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "*");
        json_builder_add_string_value(builder, "deny");
        json_builder_end_object(builder);
        if (pass == 1)
        {
            json_builder_end_object(builder);
            json_builder_end_object(builder);
        }
    }
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    return json_to_string(root, FALSE);
}

/*
 * The built-in tools and permissions a confined opencode run takes away.
 * The tool names are opencode's own (`tools:`), the permission names its
 * permission keys; MCP tools are named <server>_<tool> and appear in
 * neither list, so they keep the default (allowed, and approved by
 * --auto).  external_directory is denied as well, so a file path outside
 * the project is refused even by a tool this list missed.
 */
static const gchar * const AI_OPENCODE_CONFINE_TOOLS[] = {
    "bash", "edit", "write", "read", "glob", "grep", "list", "patch",
    "multiedit", "webfetch", "task", "lsp", NULL
};

static const gchar * const AI_OPENCODE_CONFINE_PERMISSIONS[] = {
    "bash", "edit", "read", "glob", "grep", "list", "webfetch", "task",
    "external_directory", "lsp", NULL
};

/*
 * opencode_confine_config:
 * @agent: the agent name from argv
 *
 * The OPENCODE_CONFIG_CONTENT of a confined run: @agent, a primary agent
 * with each of AI_OPENCODE_CONFINE_TOOLS off and each permission in
 * AI_OPENCODE_CONFINE_PERMISSIONS denied, and the same two at the top
 * level -- the shape opencode_no_tools_config() uses, with lists in
 * place of "*" so MCP tools stay.  An agent's rules are evaluated after
 * the global ones and last match wins, which is why the agent is a
 * fresh one of ours: a configured agent of the caller's could re-grant
 * bash in its own block.
 *
 * Returns: (transfer full): the JSON
 */
static gchar *
opencode_confine_config(const gchar *agent)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) root = NULL;
    gint pass;
    guint i;

    json_builder_begin_object(builder);
    for (pass = 0; pass < 2; pass++)
    {
        /* pass 0: the top level; pass 1: inside agent.<name>. */
        if (pass == 1)
        {
            json_builder_set_member_name(builder, "agent");
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, agent);
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "mode");
            json_builder_add_string_value(builder, "primary");
        }
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_object(builder);
        for (i = 0; AI_OPENCODE_CONFINE_TOOLS[i] != NULL; i++)
        {
            json_builder_set_member_name(builder, AI_OPENCODE_CONFINE_TOOLS[i]);
            json_builder_add_boolean_value(builder, FALSE);
        }
        json_builder_end_object(builder);
        json_builder_set_member_name(builder, "permission");
        json_builder_begin_object(builder);
        for (i = 0; AI_OPENCODE_CONFINE_PERMISSIONS[i] != NULL; i++)
        {
            json_builder_set_member_name(builder, AI_OPENCODE_CONFINE_PERMISSIONS[i]);
            json_builder_add_string_value(builder, "deny");
        }
        json_builder_end_object(builder);
        if (pass == 1)
        {
            json_builder_end_object(builder);
            json_builder_end_object(builder);
        }
    }
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    return json_to_string(root, FALSE);
}

/*
 * opencode_confine_permission_env:
 *
 * OPENCODE_PERMISSION for a confined run: the denials alone, as a JSON
 * object.  It replaces the caller's rules for this run; an allow rule
 * could not have helped a confined agent, and a deny is the point.
 *
 * Returns: (transfer full): the JSON
 */
static gchar *
opencode_confine_permission_env(void)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) root = NULL;
    guint i;

    json_builder_begin_object(builder);
    for (i = 0; AI_OPENCODE_CONFINE_PERMISSIONS[i] != NULL; i++)
    {
        json_builder_set_member_name(builder, AI_OPENCODE_CONFINE_PERMISSIONS[i]);
        json_builder_add_string_value(builder, "deny");
    }
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    return json_to_string(root, FALSE);
}

/*
 * opencode_file_servers:
 * @path: an opencode config file (JSON with comments)
 * @names: (element-type utf8): names are added here
 * @error: return location for a #GError
 *
 * The MCP servers @path declares.  A file that is not there declares
 * none; one that cannot be read or followed is an error, since a server
 * left out by name must be known by name.
 *
 * Returns: %TRUE on success
 */
static gboolean
opencode_file_servers(const gchar *path, GHashTable *names, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) local = NULL;
    g_autoptr(GList) members = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *json = NULL;
    JsonObject *root;
    JsonObject *mcp;
    GList *l;

    if (!g_file_get_contents(path, &text, NULL, &local))
    {
        if (g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT) ||
            g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOTDIR))
            return TRUE;
        g_propagate_error(error, g_steal_pointer(&local));
        return FALSE;
    }
    json = ai_config_jsonc_to_json(text);
    if (*g_strstrip(json) == '\0')
        return TRUE;
    if (!json_parser_load_from_data(parser, json, -1, error))
    {
        g_prefix_error(error, "%s: ", path);
        return FALSE;
    }
    root = ai_json_root_object(parser);
    mcp = root != NULL ? ai_json_get_object(root, "mcp") : NULL;
    if (mcp == NULL)
        return TRUE;
    members = json_object_get_members(mcp);
    for (l = members; l != NULL; l = l->next)
        g_hash_table_add(names, g_strdup(l->data));
    return TRUE;
}

/*
 * opencode_apply_isolated_mcp:
 * @self: a client whose MCP sources are the host's alone
 * @content: (nullable): the OPENCODE_CONFIG_CONTENT this run has so far
 * @launcher: its launcher
 * @error: return location for a #GError
 *
 * Leaves opencode's own MCP servers out: the working directory's config by
 * OPENCODE_DISABLE_PROJECT_CONFIG, and each server the user's own files
 * declare by `"enabled": false` in the layer that is merged last, since
 * opencode merges its configs and has no way to replace one.  The tool
 * endpoint's servers, in OPENCODE_CONFIG, are left on.
 *
 * Returns: %TRUE when the launch may go ahead
 */
static gboolean
opencode_apply_isolated_mcp(
    AiOpenCodeClient     *self,
    const gchar          *content,
    GSubprocessLauncher  *launcher,
    GError              **error
){
    static const gchar * const files[] = {
        "config.json", "opencode.json", "opencode.jsonc", NULL
    };
    g_autoptr(GHashTable) theirs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                         g_free, NULL);
    g_autoptr(GHashTable) ours = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                       g_free, NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *merged = NULL;
    g_autofree gchar *config_home = NULL;
    g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
    const gchar *config = g_subprocess_launcher_getenv(launcher, "OPENCODE_CONFIG");
    const gchar *env;
    const gchar *home;
    JsonObject *root;
    JsonObject *mcp;
    GHashTableIter iter;
    gpointer name;
    guint d;
    guint f;

    if (self->attach != NULL && self->attach[0] != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --attach cannot be used with exclusive-mcp-config: the running server has its own MCP servers");
        return FALSE;
    }

    /* From the launcher alone: g_get_user_config_dir() is this process's,
     * which a base environment replaces. */
    home = g_subprocess_launcher_getenv(launcher, "HOME");
    if (home == NULL || *home == '\0')
        home = g_get_home_dir();
    env = g_subprocess_launcher_getenv(launcher, "XDG_CONFIG_HOME");
    config_home = env != NULL && *env != '\0'
        ? g_strdup(env) : g_build_filename(home, ".config", NULL);
    g_ptr_array_add(dirs, g_build_filename(config_home, "opencode", NULL));
    g_ptr_array_add(dirs, g_build_filename(home, ".opencode", NULL));
    env = g_subprocess_launcher_getenv(launcher, "OPENCODE_CONFIG_DIR");
    if (env != NULL)
        g_ptr_array_add(dirs, g_strdup(env));
    for (d = 0; d < dirs->len; d++)
    {
        for (f = 0; files[f] != NULL; f++)
        {
            g_autofree gchar *path = g_build_filename(g_ptr_array_index(dirs, d),
                                                       files[f], NULL);

            if (!opencode_file_servers(path, theirs, error))
                return FALSE;
        }
    }
    if (config != NULL && *config != '\0' &&
        !opencode_file_servers(config, self->endpoint_config_active ? ours : theirs,
                               error))
        return FALSE;

    if (!json_parser_load_from_data(parser,
            content != NULL && *content != '\0' ? content : "{}", -1, error))
    {
        g_prefix_error(error, "OPENCODE_CONFIG_CONTENT: ");
        return FALSE;
    }
    root = ai_json_root_object(parser);
    if (root == NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "OPENCODE_CONFIG_CONTENT must be a JSON object");
        return FALSE;
    }
    mcp = ai_json_get_object(root, "mcp");
    if (mcp == NULL)
    {
        mcp = json_object_new();
        json_object_set_object_member(root, "mcp", mcp);
    }
    g_hash_table_iter_init(&iter, theirs);
    while (g_hash_table_iter_next(&iter, &name, NULL))
    {
        JsonObject *off;

        if (g_hash_table_contains(ours, name) || json_object_has_member(mcp, name))
            continue;
        off = json_object_new();
        json_object_set_boolean_member(off, "enabled", FALSE);
        json_object_set_object_member(mcp, name, off);
    }
    merged = json_to_string(json_parser_get_root(parser), FALSE);
    g_subprocess_launcher_setenv(launcher, "OPENCODE_CONFIG_CONTENT", merged, TRUE);
    g_subprocess_launcher_setenv(launcher, "OPENCODE_DISABLE_PROJECT_CONFIG", "1", TRUE);
    return TRUE;
}

/*
 * opencode_apply_confine:
 * @self: an opencode client with #AiCliClient:confine-tools set
 * @argv: the command about to run
 * @launcher: its launcher
 * @error: return location for a #GError
 *
 * As opencode_apply_no_tools(), for a confined run: the fresh agent
 * emit_execution_args() named must be there, and is defined here in
 * OPENCODE_CONFIG_CONTENT.  The MCP servers are the tool endpoint's alone
 * (opencode_apply_isolated_mcp()), and the working directory's
 * opencode.json and .opencode/, which the agent writes, stay out.  --attach
 * and --command are refused for the same reasons as with tools off.
 *
 * Returns: %TRUE when the launch may go ahead
 */
static gboolean
opencode_apply_confine(
    AiOpenCodeClient     *self,
    const gchar * const  *argv,
    GSubprocessLauncher  *launcher,
    GError              **error
){
    g_autofree gchar *config = NULL;
    g_autofree gchar *permission = NULL;
    const gchar *agent = NULL;
    guint i;

    if (argv[0] == NULL || g_strcmp0(argv[1], "run") != 0)
        return TRUE;
    if (self->attach != NULL && self->attach[0] != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --attach cannot be used with confine-tools: the running server does not read this run's confined config");
        return FALSE;
    }
    if (self->command != NULL && self->command[0] != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --command cannot be used with confine-tools: a command template can run shell commands");
        return FALSE;
    }

    /* The last --agent wins in opencode; it must be ours. */
    for (i = 1; argv[i] != NULL; i++)
    {
        if (g_strcmp0(argv[i], "--agent") == 0 && argv[i + 1] != NULL)
            agent = argv[++i];
    }
    if (agent == NULL || !g_str_has_prefix(agent, AI_OPENCODE_CONFINED_AGENT_PREFIX))
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode run with confine-tools lacks its confined agent, so it was not started");
        return FALSE;
    }

    config = opencode_confine_config(agent);
    permission = opencode_confine_permission_env();
    g_subprocess_launcher_setenv(launcher, "OPENCODE_PERMISSION", permission, TRUE);
    return opencode_apply_isolated_mcp(self, config, launcher, error);
}

/*
 * opencode_apply_no_tools:
 * @self: an opencode client with #AiCliClient:tools-disabled set
 * @argv: the command about to run
 * @launcher: its launcher
 * @error: return location for a #GError
 *
 * Makes a tools-off launch safe or refuses it.  A `run` must carry the
 * fresh --agent emit_execution_args() wrote; opencode falls back to its
 * default agent, with every tool, when the named one is missing, so the
 * agent is defined here in OPENCODE_CONFIG_CONTENT (the config layer
 * that is merged last), with OPENCODE_PERMISSION denying everything and
 * OPENCODE_DISABLE_PROJECT_CONFIG keeping the working directory's
 * opencode.json and .opencode/ out.  --attach is refused: a running
 * server never reads this environment.  So is --command: a command
 * template can run shell commands of its own.  Other subcommands
 * (`models`) send no prompt and pass.
 *
 * Returns: %TRUE when the launch may go ahead
 */
static gboolean
opencode_apply_no_tools(
    AiOpenCodeClient     *self,
    const gchar * const  *argv,
    GSubprocessLauncher  *launcher,
    GError              **error
){
    g_autofree gchar *config = NULL;
    const gchar *agent = NULL;
    guint i;

    if (argv[0] == NULL || g_strcmp0(argv[1], "run") != 0)
        return TRUE;
    if (self->attach != NULL && self->attach[0] != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --attach cannot be used with tools-disabled: the running server does not read this run's tools-off config");
        return FALSE;
    }
    if (self->command != NULL && self->command[0] != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --command cannot be used with tools-disabled: a command template can run shell commands");
        return FALSE;
    }

    /* The last --agent wins in opencode; it must be ours. */
    for (i = 1; argv[i] != NULL; i++)
    {
        if (g_strcmp0(argv[i], "--agent") == 0 && argv[i + 1] != NULL)
            agent = argv[++i];
    }
    if (agent == NULL || !g_str_has_prefix(agent, AI_OPENCODE_NO_TOOLS_AGENT_PREFIX))
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode run with tools-disabled lacks its tools-off agent, so it was not started");
        return FALSE;
    }

    config = opencode_no_tools_config(agent);
    g_subprocess_launcher_setenv(launcher, "OPENCODE_CONFIG_CONTENT", config, TRUE);
    g_subprocess_launcher_setenv(launcher, "OPENCODE_PERMISSION", "{\"*\":\"deny\"}", TRUE);
    g_subprocess_launcher_setenv(launcher, "OPENCODE_DISABLE_PROJECT_CONFIG", "1", TRUE);
    return TRUE;
}

/*
 * Spawn an opencode subprocess.
 *
 * A launcher is used whenever either the working directory or the
 * permission override is set. It used to be used only for the latter,
 * which meant working-directory was accepted, stored, and silently had no
 * effect unless skip-permissions happened to be on -- a caller that named
 * a directory to bound what the CLI could reach got the directory the
 * parent process was started in.
 *
 * --auto answers permission prompts while preserving explicit denies.
 * Do not replace OPENCODE_PERMISSION: that would erase the caller's rules.
 */
static GSubprocess *
ai_opencode_client_spawn(
    AiCliClient            *client,
    const gchar *const     *argv,
    GSubprocessFlags        flags,
    GError                **error
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(client);
    g_autoptr(GSubprocessLauncher) launcher = NULL;

    /* Properties may change after endpoint application; never silently
     * redirect a granted local callback into an already running server. */
    if (self->endpoint_config_active && self->attach != NULL && *self->attach != '\0')
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
            "OpenCode --attach cannot inject a local host MCP config; use a local run or --mcp-no-inject");
        return NULL;
    }

    /*
     * Through the factory, never a hand-rolled launcher.  This override
     * used to build its own and reproduce the base's cwd logic, and the
     * copy is what made OPENCODE_CONFIG -- the only way opencode
     * receives an MCP config at all -- get set on the client and then
     * silently dropped on the way to the child.  Anything the base
     * applies (working directory, caller environment, the tool
     * endpoint's environment) arrives here for free; this method's only
     * business is the one variable that is opencode's own.
     */
    launcher = ai_cli_client_create_launcher(client, flags);
    if (ai_cli_client_get_tools_disabled(client) &&
        !opencode_apply_no_tools(self, argv, launcher, error))
    {
        return NULL;
    }
    if (ai_cli_client_confined_internal(client) &&
        !opencode_apply_confine(self, argv, launcher, error))
    {
        return NULL;
    }
    if (ai_cli_client_get_exclusive_mcp_config(client) != NULL &&
        !ai_cli_client_get_tools_disabled(client) &&
        !ai_cli_client_confined_internal(client) &&
        !opencode_apply_isolated_mcp(self,
            g_subprocess_launcher_getenv(launcher, "OPENCODE_CONFIG_CONTENT"),
            launcher, error))
    {
        return NULL;
    }

	/* OpenCode resolves local attachments against PWD before process.cwd().
	 * A launcher chdir alone leaves the inherited shell's PWD stale. */
	{
		const gchar *cwd = ai_cli_client_get_working_directory(client);
		if (cwd != NULL && cwd[0] != '\0')
		{
			g_autofree gchar *absolute = g_canonicalize_filename(cwd, NULL);
			g_subprocess_launcher_setenv(launcher, "PWD", absolute, TRUE);
		}
	}

	/* Credentials stay off argv, including dry-run and retry commands. */
	if (self->username != NULL)
		g_subprocess_launcher_setenv(launcher, "OPENCODE_SERVER_USERNAME", self->username, TRUE);
	if (self->password != NULL)
		g_subprocess_launcher_setenv(launcher, "OPENCODE_SERVER_PASSWORD", self->password, TRUE);

    return ai_cli_launcher_spawnv(launcher, argv, error);
}

/*
 * The log levels the opencode CLI accepts. Validated here rather than
 * passed straight through: opencode is strict about its options and
 * rejects the whole invocation with its usage text, which is a much
 * worse error than one clear warning.
 */
static const gchar *AI_OPENCODE_LOG_LEVELS[] = {
    "DEBUG", "INFO", "WARN", "ERROR", NULL
};

static gboolean
log_level_is_valid(const gchar *level)
{
    gsize i;

    for (i = 0; AI_OPENCODE_LOG_LEVELS[i] != NULL; i++)
    {
        if (g_strcmp0(level, AI_OPENCODE_LOG_LEVELS[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Append a comma-separated value as the flag repeated once per item.
 * Empty items are dropped; an all-empty list emits nothing at all rather
 * than a dangling flag.
 */
static void
emit_repeated_flag(GPtrArray *args, const gchar *flag, const gchar *csv)
{
    g_auto(GStrv) parts = NULL;
    gsize i;

    if (csv == NULL || csv[0] == '\0')
        return;

    parts = g_strsplit(csv, ",", -1);

    for (i = 0; parts[i] != NULL; i++)
    {
        g_strstrip(parts[i]);
        if (parts[i][0] == '\0')
            continue;

        g_ptr_array_add(args, g_strdup(flag));
        g_ptr_array_add(args, g_strdup(parts[i]));
    }
}

/*
 * Get the executable path for the opencode CLI.
 * Checks OPENCODE_PATH environment variable first, then falls back to "opencode".
 */
static gchar *
ai_opencode_client_get_executable_path(AiCliClient *client)
{
    const gchar *env_path;

    (void)client;

    /* Check environment variable override */
    env_path = g_getenv("OPENCODE_PATH");
    if (env_path != NULL && env_path[0] != '\0')
    {
        return g_strdup(env_path);
    }

    /* Fall back to searching PATH */
    return g_strdup("opencode");
}

/*
 * Emit the flags that describe *how* opencode should run, as opposed to
 * what this particular turn is.
 *
 * Shared with the re-prompt path so the follow-up runs in the same agent,
 * the same directory, against the same server, with the same permission
 * posture. A retry that quietly dropped --auto would sit waiting for an
 * approval nobody is there to give.
 */
static void
emit_execution_args(AiOpenCodeClient *self, GPtrArray *args)
{
    const gchar *cwd;
	const gchar *effort;
	g_autofree gchar *absolute_cwd = NULL;

	/* Variants are provider-defined strings; preserve them on retries. */
	effort = ai_cli_client_get_effort_level(AI_CLI_CLIENT(self));
	if (effort != NULL && effort[0] != '\0')
	{
		g_ptr_array_add(args, g_strdup("--variant"));
		g_ptr_array_add(args, g_strdup(effort));
	}

    if (ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        /*
         * Tools off: run as an agent of our own, defined by the spawn in
         * OPENCODE_CONFIG_CONTENT with every tool off and every
         * permission denied (see opencode_no_tools_config()).  The name
         * is fresh each time, so no config file can already hold an
         * agent of that name whose rules would be merged ahead of ours.
         * The caller's agent is not used.
         */
        g_autofree gchar *uuid = g_uuid_string_random();
        g_autofree gchar *hex = NULL;
        gchar **parts = g_strsplit(uuid, "-", -1);

        hex = g_strjoinv("", parts);
        g_strfreev(parts);
        g_ptr_array_add(args, g_strdup("--agent"));
        g_ptr_array_add(args, g_strconcat(AI_OPENCODE_NO_TOOLS_AGENT_PREFIX, hex, NULL));
    }
    else if (ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        /*
         * Confined: an agent of our own, defined at spawn with the shell,
         * file and fetch tools off and denied (opencode_confine_config()),
         * fresh each time for the same reason as the tools-off agent.
         */
        g_autofree gchar *uuid = g_uuid_string_random();
        g_autofree gchar *hex = NULL;
        gchar **parts = g_strsplit(uuid, "-", -1);

        hex = g_strjoinv("", parts);
        g_strfreev(parts);
        if (self->agent != NULL && self->agent[0] != '\0')
            g_message("opencode: confine-tools is set; running as a "
                      "confined agent instead of '%s'", self->agent);
        g_ptr_array_add(args, g_strdup("--agent"));
        g_ptr_array_add(args, g_strconcat(AI_OPENCODE_CONFINED_AGENT_PREFIX, hex, NULL));
    }
    else if (self->agent != NULL && self->agent[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--agent"));
        g_ptr_array_add(args, g_strdup(self->agent));
    }

    /* Attach to a running server instead of starting one. */
    if (self->attach != NULL && self->attach[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--attach"));
        g_ptr_array_add(args, g_strdup(self->attach));
    }

    /*
     * Working directory. The spawn already makes this the child's cwd;
     * --dir additionally tells opencode which project it is in, which is
     * what decides the session store it uses. When attaching, this is a
     * path on the remote server.
     */
    cwd = ai_cli_client_get_working_directory(AI_CLI_CLIENT(self));
	if (self->directory != NULL && self->directory[0] != '\0')
		cwd = self->directory;
	else if (cwd != NULL && cwd[0] != '\0' &&
	         (self->attach == NULL || self->attach[0] == '\0'))
	{
		/* The launcher already changed cwd; do not resolve it twice. */
		absolute_cwd = g_canonicalize_filename(cwd, NULL);
		cwd = absolute_cwd;
	}
    if (cwd != NULL && cwd[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--dir"));
        g_ptr_array_add(args, g_strdup(cwd));
    }

    if (self->port > 0)
    {
        g_ptr_array_add(args, g_strdup("--port"));
        g_ptr_array_add(args, g_strdup_printf("%d", self->port));
    }

    if (self->thinking)
    {
        g_ptr_array_add(args, g_strdup("--thinking"));
    }

    /*
     * Tool access. --auto is opencode's equivalent of Claude Code's
     * --dangerously-skip-permissions: it auto-approves everything not
     * explicitly denied.
     */
    if (self->skip_permissions &&
        !ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)))
    {
        g_ptr_array_add(args, g_strdup("--auto"));
    }

    /* Global opencode flags; accepted after the `run` subcommand.  Tools
     * off and confined always run --pure: no external plugin is loaded,
     * and a plugin is code that runs on this machine. */
    if (self->pure || ai_cli_client_get_tools_disabled(AI_CLI_CLIENT(self)) ||
        ai_cli_client_confined_internal(AI_CLI_CLIENT(self)))
    {
        g_ptr_array_add(args, g_strdup("--pure"));
    }

    if (self->log_level != NULL && self->log_level[0] != '\0')
    {
        if (log_level_is_valid(self->log_level))
        {
            g_ptr_array_add(args, g_strdup("--log-level"));
            g_ptr_array_add(args, g_strdup(self->log_level));
        }
        else
        {
            g_message("opencode: unknown log level '%s'; omitting the flag. "
                      "Valid levels: DEBUG, INFO, WARN, ERROR",
                      self->log_level);
        }
    }

    if (self->print_logs)
    {
        g_ptr_array_add(args, g_strdup("--print-logs"));
    }
}

/*
 * Build command line arguments for the opencode CLI.
 *
 * Command: opencode run --format json --model <model> [...]
 * Prompt is piped via stdin (build_stdin) to avoid ARG_MAX limits.
 */
gchar **
ai_opencode_client_build_argv(
    AiCliClient *client,
    GList       *messages,
    const gchar *system_prompt,
    gint         max_tokens,
    gboolean     streaming
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(client);
    GPtrArray *args;
    const gchar *model;
    const gchar *session_id;

    (void)messages;       /* prompt goes via stdin */
    (void)max_tokens;     /* opencode has no max tokens flag */
    g_free(self->turn_system_prompt);
    self->turn_system_prompt = g_strdup(system_prompt);

    args = g_ptr_array_new();

    /* Executable (will be replaced with resolved path) */
    g_ptr_array_add(args, g_strdup("opencode"));

    /* Run command */
    g_ptr_array_add(args, g_strdup("run"));

    /* Output format — opencode only supports "json", not "stream-json" */
    g_ptr_array_add(args, g_strdup("--format"));
    g_ptr_array_add(args, g_strdup("json"));

    (void)streaming;

    /* Model */
    model = ai_cli_client_get_model(client);
    if (model == NULL)
        model = AI_OPENCODE_DEFAULT_MODEL;
    g_ptr_array_add(args, g_strdup("--model"));
    g_ptr_array_add(args, g_strdup(model));

    /* Session continuation */
    session_id = ai_cli_client_get_session_id(client);
    if (session_id != NULL && session_id[0] != '\0')
    {
        g_ptr_array_add(args, g_strconcat("--session=", session_id, NULL));
    }
    else if (self->continue_session)
    {
        /*
         * Only when there is no explicit id: --continue picks the last
         * session, which would fight a --session that names a different
         * one.
         */
        g_ptr_array_add(args, g_strdup("--continue"));
    }

    /*
     * Fork the session being continued rather than appending to it.
     * #AiCliClient:fork-session is one-shot: the base clears it once this
     * turn succeeds.
     */
    if (ai_cli_client_get_fork_session(client) &&
        ((session_id != NULL && session_id[0] != '\0') ||
         self->continue_session))
    {
        g_ptr_array_add(args, g_strdup("--fork"));
    }

    if (self->share)
    {
        g_ptr_array_add(args, g_strdup("--share"));
    }

    if (self->title != NULL && self->title[0] != '\0')
    {
        g_ptr_array_add(args, g_strdup("--title"));
        g_ptr_array_add(args, g_strdup(self->title));
    }

    /* File attachments, one --file per item. */
    emit_repeated_flag(args, "--file", self->files);
	if (self->file_paths != NULL)
	{
		gsize i;
		for (i = 0; self->file_paths[i] != NULL; i++)
		{
			g_ptr_array_add(args, g_strdup("--file"));
			g_ptr_array_add(args, g_strdup(self->file_paths[i]));
		}
	}
	if (self->command != NULL && self->command[0] != '\0')
	{
		g_ptr_array_add(args, g_strdup("--command"));
		g_ptr_array_add(args, g_strdup(self->command));
	}


    /* Agent, server, directory, permissions and the global flags. */
    emit_execution_args(self, args);

    /* NULL terminate — no positional prompt, stdin is used */
    g_ptr_array_add(args, NULL);

    return (gchar **)g_ptr_array_free(args, FALSE);
}

/*
 * Build the prompt string to pipe via stdin to the opencode CLI.
 * opencode reads from stdin when no positional prompt argument is given.
 * System prompt is prepended in <system> tags since opencode has no
 * --system-prompt flag.
 */
static gchar *
ai_opencode_client_build_stdin(
    AiCliClient *client,
    GList       *messages
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(client);
    GString *prompt;
    const gchar *sys_prompt;
    GList *l;

    prompt = g_string_new("");
	/* A command consumes literal arguments, not a chat/system wrapper. */
	if (self->command != NULL && self->command[0] != '\0')
	{
		for (l = messages; l != NULL; l = l->next)
		{
			AiMessage *message = l->data;
			if (ai_message_get_role(message) == AI_ROLE_USER)
			{
				g_autofree gchar *text = ai_message_get_text(message);
				g_string_assign(prompt, text != NULL ? text : "");
			}
		}
		return g_string_free(prompt, FALSE);
	}
    messages = ai_cli_client_messages_for_prompt(client, messages);

    /* A resumed native session already carries its system prompt. */
    sys_prompt = self->turn_system_prompt;
    if (sys_prompt == NULL || sys_prompt[0] == '\0')
        sys_prompt = ai_cli_client_get_system_prompt(client);

    if ((!ai_cli_client_get_session_persistence(client)
         || ((ai_cli_client_get_session_id(client) == NULL
              || ai_cli_client_get_session_id(client)[0] == '\0')
             && !self->continue_session))
        && sys_prompt != NULL && sys_prompt[0] != '\0')
    {
        g_string_append(prompt, "<system>\n");
        g_string_append(prompt, sys_prompt);
        g_string_append(prompt, "\n</system>");
    }

    /* Concatenate user messages */
    for (l = messages; l != NULL; l = l->next)
    {
        AiMessage *msg = l->data;
        g_autofree gchar *projected = ai_cli_client_project_message(msg);

        if (projected != NULL && projected[0] != '\0')
        {
            if (prompt->len > 0)
                g_string_append(prompt, "\n\n");

            g_string_append(prompt, projected);
        }
    }

    /* Instruct the AI to always produce a plain text response */
    /* The turn suffix: the default instruction unless the host
     * set AiCliClient:turn-suffix (see ai-cli-client.h). */
    ai_cli_client_append_turn_suffix(client, prompt);

    return g_string_free(prompt, FALSE);
}

/* Set on a response once one of its steps came with no usable cost. */
#define OC_COST_UNKNOWN_KEY "ai-opencode-cost-unknown"

/* Add step-local accounting to the turn, without overflowing AiUsage's ints.
 * Cost is supplied by OpenCode in dollars, independently of token pricing.
 *
 * A step with no usable cost makes the whole turn's cost unknown (-1), and
 * it stays unknown for the turn's later steps.  It used to count as 0: a
 * turn whose first step was unpriced and whose second cost $0.02 reported
 * $0.02 as if that were all of it (VENTURE #833). */
static void
oc_finish_step(JsonObject *part, AiResponse *response)
{
	JsonObject *tokens = ai_json_get_object(part, "tokens");
	AiUsage *previous = ai_response_get_usage(response);
	const gchar *reason = ai_json_get_string(part, "reason", "stop");
	gdouble cost = ai_json_get_double(part, "cost", -1);

	if (tokens != NULL)
	{
		gint64 input = CLAMP(ai_json_get_int(tokens, "input", 0), 0, G_MAXINT);
		gint64 output = CLAMP(ai_json_get_int(tokens, "output", 0), 0, G_MAXINT);
		g_autoptr(AiUsage) usage = NULL;
		if (previous != NULL)
		{
			input += ai_usage_get_input_tokens(previous);
			output += ai_usage_get_output_tokens(previous);
		}
		usage = ai_usage_new((gint)MIN(input, G_MAXINT), (gint)MIN(output, G_MAXINT));
		ai_response_set_usage(response, usage);
	}
	if (g_object_get_data(G_OBJECT(response), OC_COST_UNKNOWN_KEY) != NULL)
	{
		/* An earlier step was unpriced: nothing later makes the sum whole. */
	}
	else if (isfinite(cost) && cost >= 0 && cost < (gdouble)G_MAXINT64 / 1000000.0)
	{
		gint64 micros = (gint64)(cost * 1000000.0);
		gint64 previous_cost = MAX(ai_response_get_cost_micros(response), 0);
		ai_response_set_cost_micros(response,
			micros > G_MAXINT64 - previous_cost ? G_MAXINT64 : previous_cost + micros);
	}
	else
	{
		g_object_set_data(G_OBJECT(response), OC_COST_UNKNOWN_KEY, GINT_TO_POINTER(1));
		ai_response_set_cost_micros(response, -1);
	}
	ai_response_set_stop_reason(response,
		g_str_equal(reason, "length") ? AI_STOP_REASON_MAX_TOKENS :
		g_str_equal(reason, "content-filter") ? AI_STOP_REASON_CONTENT_FILTER :
		g_str_equal(reason, "tool-calls") ? AI_STOP_REASON_TOOL_USE :
		g_str_equal(reason, "error") ? AI_STOP_REASON_ERROR : AI_STOP_REASON_END_TURN);
}

/*
 * Parse JSON output from the opencode CLI.
 *
 * OpenCode returns NDJSON (newline-delimited JSON) with events:
 * {"type":"step_start",...}
 * {"type":"text","part":{"text":"response text",...}}
 * {"type":"step_finish","part":{"tokens":{"input":N,"output":N},...}}
 */
static AiResponse *
ai_opencode_client_parse_json_output(
    AiCliClient *client,
    const gchar *json_output,
    GError     **error
){
    g_autoptr(AiResponse) response = NULL;
    g_autoptr(GString) accumulated_text = NULL;
    g_autoptr(GString) tool_summary = NULL;
    gchar **lines;
    gint i;
	/* A later empty turn must never reuse a previous turn's tool summary. */
	g_clear_pointer(&AI_OPENCODE_CLIENT(client)->last_tool_summary, g_free);

    /* Create response */
    response = ai_response_new("", ai_cli_client_get_model(client));
    ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    accumulated_text = g_string_new("");
    tool_summary     = g_string_new("");

    /* Split into lines and parse each */
    lines = g_strsplit(json_output, "\n", -1);

    for (i = 0; lines[i] != NULL; i++)
    {
        g_autoptr(JsonParser) parser = NULL;
        JsonObject *obj;
        const gchar *type;
        const gchar *line = lines[i];

        /* Skip empty lines */
        if (line[0] == '\0')
        {
            continue;
        }

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, line, -1, NULL))
        {
            /* Skip unparseable lines */
            continue;
        }

        /* NULL root: a bare `null` line. See the streaming parser. */
        obj = ai_json_root_object(parser);
        if (obj == NULL)
        {
            continue;
        }

        /* Check for error — the "error" field may be a plain string or
         * a JSON object with a "message" sub-field (e.g. opencode
         * permission errors).  Handle both forms gracefully. */
        if (json_object_has_member(obj, "error") ||
            g_strcmp0(ai_json_get_string(obj, "type", NULL), "error") == 0)
        {
            JsonNode *err_node = json_object_get_member(obj, "error");
            const gchar *err_msg = NULL;
            g_autofree gchar *err_msg_tmp = NULL;

            if (err_node != NULL && JSON_NODE_HOLDS_VALUE(err_node) &&
                json_node_get_value_type(err_node) == G_TYPE_STRING)
            {
                err_msg = json_node_get_string(err_node);
            }
            else if (err_node != NULL && JSON_NODE_HOLDS_OBJECT(err_node))
            {
                JsonObject *err_obj = json_node_get_object(err_node);
                /* Try "message" first (most common), then "error" */
                err_msg = ai_json_get_string(err_obj, "message", NULL);
                if (err_msg == NULL)
                    err_msg = ai_json_get_string(err_obj, "error", NULL);
                if (err_msg == NULL)
                {
                    /*
                     * opencode's own errors nest one level deeper:
                     * {"error":{"name":"UnknownError",
                     *           "data":{"message":"..."}}}
                     * Without this the whole object was serialised into
                     * the message and the caller got raw JSON where a
                     * sentence belonged.
                     */
                    JsonObject *data_obj = ai_json_get_object(err_obj,
                                                              "data");

                    if (data_obj != NULL)
                    {
                        const gchar *name;

                        err_msg = ai_json_get_string(data_obj, "message",
                                                     NULL);

                        /* Prefix the error class when there is one:
                         * "UnknownError: ..." says more than "...". */
                        name = ai_json_get_string(err_obj, "name", NULL);
                        if (err_msg != NULL && name != NULL)
                        {
                            err_msg_tmp = g_strdup_printf("%s: %s", name,
                                                          err_msg);
                            err_msg = err_msg_tmp;
                        }
                    }
                }
            }

            /* With no reason found, the helper quotes the line. */
            ai_cli_client_set_line_error(obj, err_msg, error);
            g_strfreev(lines);
            return NULL;
        }

        /* Capture sessionID for session persistence */
        {
            const gchar *sid = ai_json_get_string(obj, "sessionID", NULL);
			if (sid == NULL)
				sid = ai_json_get_string(ai_json_get_object(obj, "part"), "sessionID", "");

            if (sid[0] != '\0' && ai_cli_client_get_session_persistence(client))
            {
                ai_cli_client_set_session_id(client, sid);
            }
        }

        type = ai_json_get_string(obj, "type", "");

        if (g_strcmp0(type, "text") == 0)
        {
            /* Extract text from part.text */
            {
                JsonObject *part = ai_json_get_object(obj, "part");

                g_string_append(accumulated_text,
                                ai_json_get_string(part, "text", ""));
            }
        }
        else if (g_strcmp0(type, "tool_use") == 0)
        {
            /*
             * The AI made a tool call. Accumulate a human-readable summary
             * so that if no text event follows (e.g. the agentic loop ended
             * on tool-calls or a call was rejected) we have something to
             * show the user rather than failing with "no text content".
             */
            {
                JsonObject *part  = ai_json_get_object(obj, "part");
                JsonObject *state;
                const gchar *tool;
                const gchar *status;

                tool = ai_json_get_string(part, "tool", "tool");
                state = ai_json_get_object(part, "state");
                status = ai_json_get_string(state, "status", "");

                if (g_strcmp0(status, "completed") == 0)
                {
                    JsonObject *inp = ai_json_get_object(state, "input");
                    const gchar *cmd = ai_json_get_string(inp, "command", "");
                    const gchar *out = ai_json_get_string(state, "output",
                                                          "");

                    if (tool_summary->len > 0)
                        g_string_append_c(tool_summary, '\n');
                    if (cmd[0] != '\0')
                        g_string_append_printf(tool_summary,
                                               "**%s:** `%s`\n```\n%s```", tool, cmd, out);
                    else
                        g_string_append_printf(tool_summary,
                                               "**%s:**\n```\n%s```", tool, out);
                }
                else if (g_strcmp0(status, "error") == 0)
                {
                    const gchar *err = ai_json_get_string(state, "error",
                                                          "unknown error");

                    if (tool_summary->len > 0)
                        g_string_append_c(tool_summary, '\n');
                    g_string_append_printf(tool_summary,
                                           "**%s:** (failed: %s)", tool, err);
                }
            }
        }
        else if (g_strcmp0(type, "step_finish") == 0)
        {
			oc_finish_step(ai_json_get_object(obj, "part"), response);
        }
    }

    g_strfreev(lines);

    /* Add accumulated text as content */
    if (accumulated_text->len > 0)
    {
        g_autoptr(AiTextContent) text_content = ai_text_content_new(accumulated_text->str);
        ai_response_add_content_block(response, (AiContentBlock *)g_steal_pointer(&text_content));
    }
    else if (tool_summary->len > 0)
    {
        /*
         * Tool calls happened but no text synthesis. Store the summary
         * so the completion callback can attempt a re-prompt for text.
         * If the re-prompt fails, this summary is used as fallback.
         */
        AiOpenCodeClient *self = AI_OPENCODE_CLIENT(client);
        g_free(self->last_tool_summary);
        self->last_tool_summary = g_strdup(tool_summary->str);
    }
    else
    {
        /* Genuinely empty — log raw output for debugging */
        g_debug("opencode: no text or tool events found in %d bytes of output; "
                  "raw output follows:\n%s",
                  (int)(json_output ? strlen(json_output) : 0),
                  json_output ? json_output : "(null)");
    }


    return (AiResponse *)g_steal_pointer(&response);
}

/*
 * Turn one opencode tool_use part into events.
 *
 * opencode reports a tool as a single part whose state advances -- pending,
 * running, completed, error -- rather than as separate start and stop
 * events. A part that arrives already "completed" is the common case, so it
 * yields both a TOOL_STARTED and a TOOL_FINISHED: the consumer's state
 * machine then looks the same for opencode as for the providers that really
 * do announce a call before answering it.
 *
 * This information used to be assembled into a markdown string and thrown
 * away the moment any text arrived, which is why a tool-heavy opencode run
 * showed nothing of what it did.
 */
static void
oc_emit_tool_part(
    JsonObject *part,
    GPtrArray  *out_events
){
    JsonObject *state;
    const gchar *tool;
    const gchar *status;
    const gchar *id;
    JsonNode *input;
    g_autoptr(AiToolUse) tool_use = NULL;

    if (part == NULL)
        return;

    tool = ai_json_get_string(part, "tool", NULL);

    if (tool == NULL || tool[0] == '\0')
        tool = "tool";

    /* opencode has spelled this both ways across versions. */
    id = ai_json_get_string(part, "callID", NULL);
    if (id == NULL)
        id = ai_json_get_string(part, "id", NULL);
    if (id == NULL)
        id = "";

    state = ai_json_get_object(part, "state");
    status = state != NULL ? ai_json_get_string(state, "status", NULL) : NULL;

    input = ai_json_get_node(state, "input");

    tool_use = ai_tool_use_new(id, tool,
                               input);

    g_ptr_array_add(out_events, ai_event_new_tool_started(tool_use));

    if (g_strcmp0(status, "completed") == 0)
    {
        const gchar *output = state != NULL ? ai_json_get_string(state, "output", NULL) : NULL;
        g_autoptr(AiToolResult) result =
            ai_tool_result_new_with_name(id, tool,
                                         output != NULL ? output : "", FALSE);

        g_ptr_array_add(out_events,
                        ai_event_new_tool_finished(tool_use, result));
    }
    else if (g_strcmp0(status, "error") == 0)
    {
        const gchar *err = state != NULL ? ai_json_get_string(state, "error", NULL) : NULL;
        g_autoptr(AiToolResult) result =
            ai_tool_result_new_with_name(id, tool,
                                         err != NULL ? err : "unknown error",
                                         TRUE);

        g_ptr_array_add(out_events,
                        ai_event_new_tool_finished(tool_use, result));
    }
}

/*
 * Parse a single NDJSON line from opencode into events.
 *
 * opencode wraps everything in {"type": ..., "part": {...}}:
 *   {"type":"text","part":{"text":"..."}}                     -> TEXT_DELTA
 *   {"type":"tool_use","part":{"tool":..,"state":{...}}}       -> tool events
 *   {"type":"step_finish","part":{"tokens":{"input":N,...}}}   -> USAGE
 *
 * Note that --format json is the only format opencode has; there is no
 * stream-json. The lines still arrive as the run progresses, so reading them
 * incrementally is what makes it feel live.
 */
static gboolean
ai_opencode_client_parse_stream_events(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    GPtrArray    *out_events,
    GError      **error
){
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    JsonObject *part;
    const gchar *type;
    const gchar *session_id;

    if (line == NULL || line[0] == '\0')
    {
        return TRUE;
    }

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, line, -1, error))
    {
        g_clear_error(error);
        return TRUE;
    }

    /*
     * A bare `null` document parses successfully and yields a NULL root, and
     * JSON_NODE_HOLDS_OBJECT() would dereference it -- a critical, which is
     * fatal under G_DEBUG=fatal-warnings. Subprocess stdout is untrusted, so
     * the NULL check comes first; ai_json_root_object() is that check.
     */
    obj = ai_json_root_object(parser);

    if (obj == NULL)
    {
        return TRUE;
    }
    type = ai_json_get_string(obj, "type", NULL);
    part = ai_json_get_object(obj, "part");

    /* Startup and MCP failures can arrive as an error event with exit 0.
     * Reuse the nonstreaming decoder so neither delivery mode hides them. */
    if (json_object_has_member(obj, "error") || g_strcmp0(type, "error") == 0)
    {
        g_autoptr(AiResponse) failed = ai_opencode_client_parse_json_output(client, line, error);
        return failed != NULL;
    }

    /* opencode spells this camelCase, unlike the rest of its payload. */
    session_id = ai_json_get_string(obj, "sessionID", NULL);
    if (session_id == NULL && part != NULL)
        session_id = ai_json_get_string(part, "sessionID", NULL);

    if (session_id != NULL && session_id[0] != '\0' &&
        ai_cli_client_get_session_persistence(client))
    {
        ai_cli_client_set_session_id(client, session_id);
    }

    if (g_strcmp0(type, "text") == 0)
    {
        const gchar *text = part != NULL ? ai_json_get_string(part, "text", NULL) : NULL;

        if (text != NULL && text[0] != '\0')
            g_ptr_array_add(out_events, ai_event_new_text_delta(text));
    }
    else if (g_strcmp0(type, "tool_use") == 0)
    {
        oc_emit_tool_part(part, out_events);
    }
	else if (g_strcmp0(type, "reasoning") == 0)
	{
		const gchar *text = ai_json_get_string(part, "text", "");
		if (text[0] != '\0')
			g_ptr_array_add(out_events, ai_event_new_thinking_delta(text));
	}
    else if (g_strcmp0(type, "step_finish") == 0)
    {
		oc_finish_step(part, response);
		if (ai_response_get_usage(response) != NULL)
			g_ptr_array_add(out_events, ai_event_new_usage(
				ai_response_get_usage(response), ai_response_get_cost_micros(response)));
    }

    return TRUE;
}

/*
 * The pre-event contract, kept because callers and tests still use it.
 * A projection of parse_stream_events rather than a second implementation.
 */
static gboolean
ai_opencode_client_parse_stream_line(
    AiCliClient  *client,
    const gchar  *line,
    AiResponse   *response,
    gchar       **delta_text,
    GError      **error
){
    g_autoptr(GPtrArray) events =
        g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);

    *delta_text = NULL;

    if (!ai_opencode_client_parse_stream_events(client, line, response,
                                                events, error))
    {
        return FALSE;
    }

    *delta_text = ai_cli_client_events_to_delta(events);
    return TRUE;
}

/*
 * Destructor — free instance data.
 */
static void
ai_opencode_client_finalize(GObject *object)
{
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(object);

    g_free(self->last_tool_summary);
    g_free(self->agent);
    g_free(self->title);
    g_free(self->files);
    g_free(self->attach);
    g_free(self->log_level);
    g_free(self->turn_system_prompt);

    g_free(self->saved_opencode_config);
	g_free(self->command);
	g_free(self->username);
	g_free(self->password);
	g_free(self->directory);
	g_strfreev(self->file_paths);
    G_OBJECT_CLASS(ai_opencode_client_parent_class)->finalize(object);
}

/*
 * opencode has no --mcp-config flag; verified against 1.18.18, whose
 * `run --help` lists none.  What it does honour is OPENCODE_CONFIG,
 * naming a JSON file merged after the global config and before the
 * project one -- additive, and deferential to the user's own
 * opencode.json, which is the same posture as claude's --mcp-config
 * without --strict-mcp-config.
 *
 * The schema in that file is opencode's, not claude's, which is exactly
 * why the kind is distinct: the host writes the dialect, this client
 * only decides how it is carried.
 *
 * OPENCODE_CONFIG_CONTENT would take the JSON inline, but it merges at
 * "local" scope and so beats the user's project config -- too much
 * authority for a tool injection, and a large blob in the environment
 * adds an E2BIG failure mode for nothing.
 */
static const gchar * const opencode_endpoint_kinds[] = {
    AI_ENDPOINT_KIND_ENV,
    AI_ENDPOINT_KIND_MCP_CONFIG_OPENCODE,
    NULL
};

static gboolean
ai_opencode_client_endpoint_applied(
    AiCliClient            *client,
    const AiAgentEndpoint  *endpoint,
    GError                **error
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(client);

    /* Restore the caller's setting before replacing or revoking a grant. */
    if (self->endpoint_config_active)
    {
        if (self->saved_opencode_config != NULL)
            ai_cli_client_set_env(client, "OPENCODE_CONFIG", self->saved_opencode_config);
        else
            ai_cli_client_unset_env(client, "OPENCODE_CONFIG");
        g_clear_pointer(&self->saved_opencode_config, g_free);
        self->endpoint_config_active = FALSE;
    }

    if (endpoint != NULL
        && g_strcmp0(endpoint->kind,
                     AI_ENDPOINT_KIND_MCP_CONFIG_OPENCODE) == 0)
    {
        /* --attach uses an already running server, which never reads this
         * child's temporary config. Refuse instead of advertising lost tools. */
        if (self->attach != NULL && *self->attach != '\0')
        {
            g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                "OpenCode --attach cannot inject a local host MCP config; use a local run or --mcp-no-inject");
            return FALSE;
        }
        self->saved_opencode_config = g_strdup(ai_cli_client_get_env(client, "OPENCODE_CONFIG"));
        self->endpoint_config_active = TRUE;
        ai_cli_client_set_env(client, "OPENCODE_CONFIG", endpoint->value);
    }

    return TRUE;
}

/*
 * opencode has no single home: its config is under XDG_CONFIG_HOME and its
 * login (auth.json) under XDG_DATA_HOME, so an account is all three XDG
 * roots moved into one directory.
 */
static const gchar * const opencode_config_dir_env[] = { "XDG_CONFIG_HOME=config", "XDG_DATA_HOME=data", "XDG_STATE_HOME=state", NULL };

/*
 * What opencode prints when it is limited, throttled or signed out.  From
 * opencode's source: v1.19.5 packages/opencode/src/session/retry.ts
 * (Go-plan and free-tier limits, the retryable rate-limit texts),
 * provider/error.ts (quota, plan, 401) and session/message-v2.ts
 * (ProviderAuthError); and the v2 rewrite's
 * packages/core/src/session/to-session-error.ts, whose error types
 * ("provider.rate-limit", "provider.auth", "provider.quota", ...) appear in
 * the serialised error object when there is no message to read:
 *
 *   "Usage limit reached. It will reset in 3 hours 20 minutes. ..."
 *   "Free usage exceeded, subscribe to Go"   "Free limit reached"
 *   "Workspace usage limit reached. Model use is paused until the limit
 *    resets."  "ChatGPT usage limit reached. ..."
 *   "You've reached the spend limit for this model. ..."
 *   "Quota exceeded. Check your plan and billing details."
 *   "Too Many Requests"  (and "rate limit", "rate_limit", "rate-limit")
 *   "ProviderAuthError: ..."  "Unauthorized: request was blocked by a
 *    gateway or proxy. ... try running `opencode auth login ...`"
 *   "This ChatGPT connection is no longer valid. Reconnect to ChatGPT."
 */
static const AiCliLimitPattern opencode_limit_patterns[] = {
    { AI_ERROR_SESSION_LIMIT, "usage limit reached" },
    { AI_ERROR_SESSION_LIMIT, "free usage exceeded" },
    { AI_ERROR_SESSION_LIMIT, "free limit reached" },
    { AI_ERROR_SESSION_LIMIT, "provider.free-limit" },
    { AI_ERROR_SESSION_LIMIT, "provider.go-limit" },
    { AI_ERROR_SESSION_LIMIT, "provider.chatgpt-limit" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "spend limit" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "budget-limit" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "quota exceeded" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "insufficient_quota" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "provider.quota" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "to use codex with your chatgpt plan" },
    { AI_ERROR_RATE_LIMITED, "too many requests" },
    { AI_ERROR_RATE_LIMITED, "rate limit" },
    { AI_ERROR_RATE_LIMITED, "rate_limit" },
    { AI_ERROR_RATE_LIMITED, "rate-limit" },
    { AI_ERROR_INVALID_API_KEY, "providerautherror" },
    { AI_ERROR_INVALID_API_KEY, "provider.auth" },
    { AI_ERROR_INVALID_API_KEY, "opencode auth login" },
    { AI_ERROR_INVALID_API_KEY, "unauthorized" },
    { AI_ERROR_INVALID_API_KEY, "connection is no longer valid" },
    { AI_ERROR_INVALID_API_KEY, "check credentials" },
    { 0, NULL }
};

/* What each permission mode is in this CLI's own settings. */
static const AiCliModeRow opencode_modes[] = {
    { AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
    { AI_PERMISSION_MODE_PLAN, FALSE, "agent", "plan" },
    { AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_opencode_client_class_init(AiOpenCodeClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiCliClientClass *cli_class = AI_CLI_CLIENT_CLASS(klass);

    object_class->finalize     = ai_opencode_client_finalize;
    object_class->get_property = ai_opencode_client_get_property;
    object_class->set_property = ai_opencode_client_set_property;

    /* Override virtual methods */
    ai_cli_client_class_set_modes(cli_class, opencode_modes, NULL,
        "opencode takes its permissions from its own configuration, which allows most things by default, and has no option for this.");
    cli_class->get_executable_path = ai_opencode_client_get_executable_path;
    ai_cli_limit_register(G_TYPE_FROM_CLASS(klass), "opencode", opencode_limit_patterns);
    cli_class->endpoint_applied = ai_opencode_client_endpoint_applied;
    cli_class->endpoint_kinds = opencode_endpoint_kinds;
    cli_class->config_dir_env = opencode_config_dir_env;
    /*
     * --fork, with --session or --continue (opencode 1.19.6's `run
     * --help`: "fork the session before continuing").  The forked run's
     * events carry the new sessionID, which the parsers already record.
     */
    cli_class->fork_support = AI_CLI_FORK_SUPPORT_AT_END;
    cli_class->build_argv = ai_opencode_client_build_argv;
    cli_class->build_stdin = ai_opencode_client_build_stdin;
    cli_class->parse_json_output = ai_opencode_client_parse_json_output;
    cli_class->parse_stream_line = ai_opencode_client_parse_stream_line;
    cli_class->parse_stream_events = ai_opencode_client_parse_stream_events;

    /*
     * opencode is the one wrapper that needs more than a working directory
     * from the launcher, so it is the one that overrides spawn.
     */
    cli_class->spawn = ai_opencode_client_spawn;
	cli_class->check_exit_status = TRUE;
    /*
     * Tools off is honoured: a fresh agent with every tool off and every
     * permission denied, defined in OPENCODE_CONFIG_CONTENT, plus --pure.
     * See opencode_apply_no_tools().
     */
    cli_class->can_disable_tools = TRUE;
    /*
     * Confined is honoured the same way, with lists in place of "*" so
     * MCP tools stay: see opencode_apply_confine().  Not checked against
     * a live opencode on the machine this was written on (none was
     * installed); tests/test-cli-confine-tools.c pins the config.
     */
    cli_class->can_confine_tools = TRUE;

    /**
     * AiOpenCodeClient:skip-permissions:
     *
     * Whether to auto-approve every permission prompt, enabling fully
     * autonomous headless operation.
     *
     * This passes `--auto`, answering prompts but preserving explicit
     * denies in the OpenCode configuration and OPENCODE_PERMISSION.
     */
    oc_properties[PROP_SKIP_PERMISSIONS] =
        g_param_spec_boolean("skip-permissions",
                             "Skip Permissions",
                             "Whether to auto-approve all opencode permission prompts",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:agent:
     *
     * The agent to run as, passed as `--agent`.
     */
    oc_properties[PROP_AGENT] =
        g_param_spec_string("agent",
                            "Agent",
                            "Agent to use (--agent)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:title:
     *
     * A title for the session, passed as `--title`. Without one opencode
     * derives a title from the prompt, which for a piped prompt means the
     * first line of whatever the caller assembled.
     */
    oc_properties[PROP_TITLE] =
        g_param_spec_string("title",
                            "Title",
                            "Title for the session (--title)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:files:
     *
     * Comma-separated paths to attach to the message. Each becomes its own
     * `--file <path>` pair.
     */
    oc_properties[PROP_FILES] =
        g_param_spec_string("files",
                            "Files",
                            "Comma-separated file attachments (--file)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:attach:
     *
     * URL of a running opencode server to attach to, e.g.
     * "http://localhost:4096", passed as `--attach`. When set,
     * #AiCliClient:working-directory names a path on that server rather
     * than a local one.
     *
     * The username and password properties override the corresponding
     * OPENCODE_SERVER_USERNAME and OPENCODE_SERVER_PASSWORD environment
     * variables in the child, without exposing credentials on argv.
     */
    oc_properties[PROP_ATTACH] =
        g_param_spec_string("attach",
                            "Attach",
                            "URL of a running opencode server (--attach)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:log-level:
     *
     * One of "DEBUG", "INFO", "WARN" or "ERROR", passed as `--log-level`.
     * Anything else is dropped with a warning, because opencode rejects an
     * invalid value by refusing the whole invocation.
     */
    oc_properties[PROP_LOG_LEVEL] =
        g_param_spec_string("log-level",
                            "Log Level",
                            "CLI --log-level (DEBUG, INFO, WARN, ERROR)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:port:
     *
     * Port for the local opencode server, passed as `--port`. Zero, the
     * default, omits the flag and lets opencode pick one.
     */
    oc_properties[PROP_PORT] =
        g_param_spec_int("port",
                         "Port",
                         "Port for the local server (--port); 0 to omit",
                         0, 65535, 0,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:share:
     *
     * Whether to pass `--share`, publishing a shareable link to the
     * session. Off by default: a session can contain anything the prompt
     * and the repository did.
     */
    oc_properties[PROP_SHARE] =
        g_param_spec_boolean("share",
                             "Share",
                             "Whether to share the session (--share)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:continue-session:
     *
     * Whether to pass `--continue`, resuming the most recent session when
     * no #AiCliClient:session-id is known. An explicit session id wins.
     */
    oc_properties[PROP_CONTINUE_SESSION] =
        g_param_spec_boolean("continue-session",
                             "Continue Session",
                             "Whether to continue the last session (--continue)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:thinking:
     *
     * Whether to pass `--thinking`, making opencode emit reasoning blocks.
     */
    oc_properties[PROP_THINKING] =
        g_param_spec_boolean("thinking",
                             "Thinking",
                             "Whether to show thinking blocks (--thinking)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:pure:
     *
     * Whether to pass `--pure`, running without external plugins. Useful
     * when a run has to be reproducible regardless of what the host has
     * installed.
     */
    oc_properties[PROP_PURE] =
        g_param_spec_boolean("pure",
                             "Pure",
                             "Whether to run without external plugins (--pure)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiOpenCodeClient:print-logs:
     *
     * Whether to pass `--print-logs`, sending opencode's logs to stderr.
     * They do not disturb the parsed output, which is read from stdout,
     * and they are included in the error message when a run fails.
     */
    oc_properties[PROP_PRINT_LOGS] =
        g_param_spec_boolean("print-logs",
                             "Print Logs",
                             "Whether to print logs to stderr (--print-logs)",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiOpenCodeClient:command:
	 *
	 * Named OpenCode command; the last user message supplies literal arguments.
	 */
	oc_properties[PROP_COMMAND] = g_param_spec_string("command", "command",
		"Named OpenCode command; the last user message supplies literal arguments.", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiOpenCodeClient:username:
	 *
	 * Server username, delivered through OPENCODE_SERVER_USERNAME in the child environment.
	 */
	oc_properties[PROP_USERNAME] = g_param_spec_string("username", "username",
		"Server username, delivered through OPENCODE_SERVER_USERNAME in the child environment.", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiOpenCodeClient:password:
	 *
	 * Server password, delivered through OPENCODE_SERVER_PASSWORD, never argv.
	 */
	oc_properties[PROP_PASSWORD] = g_param_spec_string("password", "password",
		"Server password, delivered through OPENCODE_SERVER_PASSWORD, never argv.", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiOpenCodeClient:directory:
	 *
	 * OpenCode --dir override, independent of the local working-directory; useful for remote servers.
	 */
	oc_properties[PROP_DIRECTORY] = g_param_spec_string("directory", "directory",
		"OpenCode --dir override, independent of the local working-directory; useful for remote servers.", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiOpenCodeClient:file-paths:
	 *
	 * Exact attachment paths as a string vector, including commas and spaces.
	 * Appended after the legacy comma-separated files property.
	 */
	oc_properties[PROP_FILE_PATHS] = g_param_spec_boxed("file-paths", "File paths",
		"Exact attachment paths (--file)", G_TYPE_STRV,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, oc_properties);
}

static void
ai_opencode_client_init(AiOpenCodeClient *self)
{
    (void)self;

    /* Set default model */
    ai_cli_client_set_model(AI_CLI_CLIENT(self), AI_OPENCODE_DEFAULT_MODEL);
}

/*
 * AiProvider interface implementation
 */

static AiProviderType
ai_opencode_client_get_provider_type(AiProvider *provider)
{
    (void)provider;
    return AI_PROVIDER_OPENCODE;
}

static const gchar *
ai_opencode_client_get_name(AiProvider *provider)
{
    (void)provider;
    return "OpenCode";
}

static const gchar *
ai_opencode_client_get_default_model(AiProvider *provider)
{
    (void)provider;
    return AI_OPENCODE_DEFAULT_MODEL;
}

/* Each async subprocess owns its cancellation and deadline sources. Sources
 * attach to the caller's context and are destroyed by pointer on completion. */
typedef struct
{
	GSubprocess *process; /* borrowed from the enclosing operation */
	GCancellable *cancellable;
	GSource *deadline;
	GSource *cancel_source;
	gboolean timed_out;
} OcIo;

static gboolean
oc_io_timeout(gpointer user_data)
{
	OcIo *io = user_data;
	io->timed_out = TRUE;
	g_subprocess_force_exit(io->process);
	g_cancellable_cancel(io->cancellable);
	return G_SOURCE_REMOVE;
}

static gboolean
oc_io_cancel(GCancellable *cancellable, gpointer user_data)
{
	OcIo *io = user_data;
	(void)cancellable;
	g_subprocess_force_exit(io->process);
	g_cancellable_cancel(io->cancellable);
	return G_SOURCE_REMOVE;
}

static void
oc_io_start(OcIo *io, AiCliClient *client, GSubprocess *process, GTask *task)
{
	GCancellable *caller = g_task_get_cancellable(task);
	gint timeout = ai_cli_client_get_process_timeout_ms(client);
	io->process = process;
	io->cancellable = g_cancellable_new();
	if (timeout > 0)
	{
		io->deadline = g_timeout_source_new(timeout);
		g_source_set_callback(io->deadline, oc_io_timeout, io, NULL);
		g_source_attach(io->deadline, g_task_get_context(task));
	}
	if (caller != NULL)
	{
		io->cancel_source = g_cancellable_source_new(caller);
		g_source_set_callback(io->cancel_source, G_SOURCE_FUNC(oc_io_cancel), io, NULL);
		g_source_attach(io->cancel_source, g_task_get_context(task));
	}
}

static void
oc_io_clear(OcIo *io)
{
	if (io->deadline != NULL)
	{
		g_source_destroy(io->deadline);
		g_clear_pointer(&io->deadline, g_source_unref);
	}
	if (io->cancel_source != NULL)
	{
		g_source_destroy(io->cancel_source);
		g_clear_pointer(&io->cancel_source, g_source_unref);
	}
	g_clear_object(&io->cancellable);
}

/* Finish pipe communication before parsing; a timeout is never a fallback
 * answer, and killing a process must not call get_exit_status on a signal. */
static gboolean
oc_io_finish(OcIo *io, GAsyncResult *result, gchar **out, gchar **err, GError **error)
{
	gboolean ok = ai_subprocess_communicate_tail_finish(io->process, result, out, err, error);
	if (!ok)
		g_subprocess_force_exit(io->process);
	if (io->timed_out)
	{
		g_clear_error(error);
		g_set_error_literal(error, AI_ERROR, AI_ERROR_TIMEOUT, "OpenCode process exceeded its deadline");
		ok = FALSE;
	}
	oc_io_clear(io);
	return ok;
}

/*
 * "CLI failed (exit N; stderr: <tail>)", or "signal N"; stdout's tail
 * stands in when stderr is empty.  Shared with every CLI provider.
 */
static void
oc_exit_error(GSubprocess *process, const gchar *out, const gchar *err, GError **error)
{
	g_propagate_error(error, ai_cli_client_new_exit_error(process,
		AI_ERROR_CLI_EXECUTION, err, out));
}

/* Async chat completion callback data. */
typedef struct
{
    AiOpenCodeClient *client;
    GTask            *task;
    GSubprocess      *subprocess;
	OcIo io;
	AiCliForkTurn *fork_turn;	/* NULL unless this turn forks */
} ChatAsyncData;

static void
chat_async_data_free(ChatAsyncData *data)
{
	oc_io_clear(&data->io);
    /*
     * g_task_return_*() does NOT consume the reference the async function
     * took from g_task_new(); it owns that until the operation is finished
     * with.  The early-error paths unref directly, so only the completion
     * paths -- the ones that hand the task to `data` -- reach here, and
     * every one of them leaked a GTask and everything it referenced: the
     * task holds the source object, so a leaked task leaked the client, its
     * config, and their strings.
     *
     * Safe against the retry hand-off, which sets data->task to NULL before
     * freeing precisely so the task survives into the second attempt.
     *
     * A fork still held here was never settled as a success, so every
     * failure path settles it as a failure just by freeing.
     */
	if (data->fork_turn != NULL)
		ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
			g_steal_pointer(&data->fork_turn), NULL);
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->subprocess);
    g_slice_free(ChatAsyncData, data);
}

/*
 * Retry data — used when the AI made tool calls but produced no text.
 * We re-prompt asking for a plain-text summary; if that also fails
 * we fall back to the raw tool_summary string.
 */
typedef struct
{
    AiOpenCodeClient *client;
    GTask            *task;
    GSubprocess      *subprocess;
    gchar            *tool_summary;
	AiResponse *original;
	OcIo io;
} RetryAsyncData;

static void
retry_async_data_free(RetryAsyncData *data)
{
	oc_io_clear(&data->io);
    g_clear_object(&data->task);
    g_clear_object(&data->client);
    g_clear_object(&data->subprocess);
    g_free(data->tool_summary);
	g_clear_object(&data->original);
    g_slice_free(RetryAsyncData, data);
}

static void
on_retry_communicate_complete(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
)
{
    RetryAsyncData *data = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *stdout_data = NULL;
    g_autofree gchar *stderr_data = NULL;
    AiCliClientClass *klass;
    AiResponse *response = NULL;

	(void)source;
    if (!oc_io_finish(&data->io, result, &stdout_data, &stderr_data, &error))
    {
		g_task_return_error(data->task, g_steal_pointer(&error));
		retry_async_data_free(data);
		return;
    }

    if (!g_subprocess_get_successful(data->subprocess))
        goto fallback;

    if (stdout_data == NULL || stdout_data[0] == '\0')
        goto fallback;

    klass = AI_CLI_CLIENT_GET_CLASS(data->client);
    response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
                                         stdout_data, &error);

    if (response != NULL &&
        ai_response_get_content_blocks(response) != NULL)
    {
		/* The summary is another paid step of the same logical turn. */
		ai_cli_response_add_first_run(response, data->original);

        /* Re-prompt succeeded — return the synthesized text */
        g_task_return_pointer(data->task, response, g_object_unref);
        retry_async_data_free(data);
        return;
    }

    g_clear_object(&response);

fallback:
    g_clear_error(&error);
    g_debug("opencode: re-prompt failed, using tool summary as fallback");

    response = g_object_ref(data->original);
    {
        g_autoptr(AiTextContent) tc = ai_text_content_new(data->tool_summary);
        ai_response_add_content_block(response,
            (AiContentBlock *)g_steal_pointer(&tc));
    }
    ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    g_task_return_pointer(data->task, response, g_object_unref);
    retry_async_data_free(data);
}

/*
 * The re-prompt's command line.  argv[0] is a placeholder; the
 * preparation worker resolves the executable (VENTURE #322).
 */
static gchar **
build_retry_argv(
    AiCliClient  *cli,
    gpointer      data,
    gchar       **out_stdin
){
    AiOpenCodeClient *client = AI_OPENCODE_CLIENT(cli);
    g_autoptr(GPtrArray) rargs = NULL;
    const gchar *model;
    const gchar *sid;

    (void)data;

    model = ai_cli_client_get_model(cli);
    sid = ai_cli_client_get_session_id(cli);

    rargs = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rargs, g_strdup("opencode"));
    g_ptr_array_add(rargs, g_strdup("run"));
    g_ptr_array_add(rargs, g_strdup("--format"));
    g_ptr_array_add(rargs, g_strdup("json"));
    g_ptr_array_add(rargs, g_strdup("--model"));
    g_ptr_array_add(rargs,
        g_strdup(model ? model : AI_OPENCODE_DEFAULT_MODEL));
    g_ptr_array_add(rargs, g_strconcat("--session=", sid, NULL));
    /* Same agent, directory, server and permission posture as the turn. */
    emit_execution_args(client, rargs);
    g_ptr_array_add(rargs, NULL);

    *out_stdin = g_strdup(
        "Provide a concise plain-text summary of what you just did. "
        "Do NOT use any tools.");

    return (gchar **)g_ptr_array_free(g_steal_pointer(&rargs), FALSE);
}

static void
retry_could_not_start(RetryAsyncData *retry)
{
    AiResponse *response;
    g_autoptr(AiTextContent) tc = NULL;

    g_debug("opencode: re-prompt could not start, using tool summary as fallback");
    response = g_object_ref(retry->original);
    tc = ai_text_content_new(retry->tool_summary);
    ai_response_add_content_block(response,
        (AiContentBlock *)g_steal_pointer(&tc));
    ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    g_task_return_pointer(retry->task, response, g_object_unref);
    retry_async_data_free(retry);
}

static void
on_retry_prepared(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    RetryAsyncData *retry = user_data;
    g_autoptr(GError) err = NULL;
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *stdin_data = NULL;

    argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(source), result,
                                               &stdin_data, &err);
    /* Cancelled during lookup: no CLI, no summary fallback (VENTURE #345). */
    if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        g_task_return_error(retry->task, g_steal_pointer(&err));
        retry_async_data_free(retry);
        return;
    }

    if (argv != NULL)
        retry->subprocess = ai_cli_client_spawn(
            AI_CLI_CLIENT(source),
            (const gchar *const *)argv,
            G_SUBPROCESS_FLAGS_STDIN_PIPE |
            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
            G_SUBPROCESS_FLAGS_STDERR_PIPE,
            &err);

    if (retry->subprocess == NULL)
    {
        g_debug("opencode: re-prompt: %s",
                err != NULL ? err->message : "no command line");
        retry_could_not_start(retry);
        return;
    }

    oc_io_start(&retry->io, AI_CLI_CLIENT(retry->client), retry->subprocess,
                retry->task);
    g_debug("opencode: no text in response, re-prompting for summary "
            "(session=%s)",
            ai_cli_client_get_session_id(AI_CLI_CLIENT(retry->client)));
    ai_subprocess_communicate_tail_async(retry->subprocess, stdin_data,
                                         retry->io.cancellable,
                                         on_retry_communicate_complete, retry);
}

/*
 * Returns TRUE once preparation is scheduled.  Without a captured session
 * a retry would start an unrelated turn, and that still returns FALSE
 * with no I/O.  The lookup itself is on the preparation worker.
 */
static gboolean
attempt_text_retry(
    AiOpenCodeClient *client,
    GTask            *task,
    AiResponse       *original,
    const gchar      *tool_summary
)
{
    RetryAsyncData *retry;
    const gchar *sid;

    sid = ai_cli_client_get_session_id(AI_CLI_CLIENT(client));
    if (sid == NULL || sid[0] == '\0')
        return FALSE;

    retry = g_slice_new0(RetryAsyncData);
    retry->client = g_object_ref(client);
    retry->task = task;
    retry->tool_summary = g_strdup(tool_summary);
    retry->original = g_object_ref(original);

    ai_cli_client_prepare_argv_async(AI_CLI_CLIENT(client), build_retry_argv,
                                     NULL, g_task_get_cancellable(task),
                                     on_retry_prepared, retry);

    return TRUE;
}

/*
 * A failed turn settles its fork -- the original session id back, the
 * fork still asked for -- before the task is answered, so the caller's
 * callback, which can run inside g_task_return_*(), sees what the turn
 * left.  Freeing the data would settle it too, but only afterwards.
 */
static void
fork_turn_failed(ChatAsyncData *data)
{
    if (data->fork_turn != NULL)
        ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
                                    g_steal_pointer(&data->fork_turn), NULL);
}

static void
on_chat_communicate_complete(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ChatAsyncData *data = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *stdout_data = NULL;
    g_autofree gchar *stderr_data = NULL;
    AiCliClientClass *klass;
    AiResponse *response;

	(void)source;
    if (!oc_io_finish(&data->io, result, &stdout_data, &stderr_data, &error))
    {
        fork_turn_failed(data);
        g_task_return_error(data->task, g_steal_pointer(&error));
        chat_async_data_free(data);
        return;
    }

    /*
     * Parse before judging the exit status.
     *
     * A failing opencode run exits non-zero *and* prints a structured
     * error event on stdout, with stderr empty:
     *
     *   {"type":"error","error":{"name":"UnknownError",
     *                            "data":{"message":"..."}}}
     *
     * Reporting the status first meant reporting an empty stderr, or the
     * raw JSON, instead of the sentence inside it. The parser turns that
     * event into a real message, so it gets first refusal; the status is
     * only consulted when there is nothing parseable to report.
     */
    if (stdout_data != NULL && stdout_data[0] != '\0')
    {
        klass = AI_CLI_CLIENT_GET_CLASS(data->client);
        response = klass->parse_json_output(AI_CLI_CLIENT(data->client),
                                            stdout_data, &error);

        if (response == NULL)
        {
            /* The CLI's own words, then what the exit and stderr add. */
            ai_cli_client_append_exit_detail(error, data->subprocess,
                                             stderr_data);
            fork_turn_failed(data);
            g_task_return_error(data->task, g_steal_pointer(&error));
            chat_async_data_free(data);
            return;
        }
    }
    else
    {
        if (!g_subprocess_get_successful(data->subprocess))
        {
			oc_exit_error(data->subprocess, stdout_data, stderr_data, &error);
			fork_turn_failed(data);
			g_task_return_error(data->task, g_steal_pointer(&error));
        }
        else
        {
            fork_turn_failed(data);
            g_task_return_new_error(data->task, AI_ERROR,
                                    AI_ERROR_CLI_PARSE_ERROR,
                                    "CLI produced no output");
        }

        chat_async_data_free(data);
        return;
    }

	/* Structured errors get first refusal, but text is not proof of success. */
	if (!g_subprocess_get_successful(data->subprocess))
	{
		g_object_unref(response);
		oc_exit_error(data->subprocess, stdout_data, stderr_data, &error);
		fork_turn_failed(data);
		g_task_return_error(data->task, g_steal_pointer(&error));
		chat_async_data_free(data);
		return;
	}

	/*
	 * The turn itself is over, and the fork with it.  Settled before any
	 * summary retry: that continues the copy's id, which is already the
	 * client's session id, and never passes --fork.
	 */
	ai_cli_client_fork_turn_end(AI_CLI_CLIENT(data->client),
		g_steal_pointer(&data->fork_turn), response);

    /*
     * If the AI only made tool calls without synthesizing text, attempt
     * a follow-up prompt asking it to summarize; fall back to raw
     * tool output if the retry also fails.
     */
    if (ai_response_get_content_blocks(response) == NULL &&
        data->client->last_tool_summary != NULL)
    {
        if (attempt_text_retry(data->client, data->task, response,
                                data->client->last_tool_summary))
        {
            g_object_unref(response);
            data->task = NULL;   /* retry owns the task now */
            chat_async_data_free(data);
            return;
        }

        /* Retry could not start — use tool summary as fallback */
        {
            g_autoptr(AiTextContent) tc = ai_text_content_new(
                data->client->last_tool_summary);
            ai_response_add_content_block(response,
                (AiContentBlock *)g_steal_pointer(&tc));
        }
        ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    }

    g_task_return_pointer(data->task, response, g_object_unref);
    chat_async_data_free(data);
}

/*
 * Back on the turn's context with argv and stdin, built here and with
 * their files written and the executable found on a worker
 * (VENTURE #291): spawn, and start talking to the CLI.
 */
static void
on_opencode_chat_prepared(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(source);
    GTask *task = user_data;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *stdin_buf = NULL;
    g_autoptr(GSubprocess) subprocess = NULL;
    ChatAsyncData *data;

    argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(self), result,
                                               &stdin_buf, &error);
    if (argv == NULL)
    {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /* Spawn with caller environment, credentials and the MCP endpoint. */
    subprocess = ai_cli_client_spawn(
        AI_CLI_CLIENT(self), (const gchar *const *)argv,
        G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_PIPE,
        &error);
    if (subprocess == NULL)
    {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /* Set up callback data */
    data = g_slice_new0(ChatAsyncData);
    data->client = g_object_ref(self);
    data->task = task;
    data->subprocess = g_object_ref(subprocess);
	data->fork_turn = ai_cli_client_fork_turn_begin(AI_CLI_CLIENT(self));
	oc_io_start(&data->io, AI_CLI_CLIENT(self), subprocess, task);

    /* Start async communication — stdin_buf is the prompt piped to opencode */
    ai_subprocess_communicate_tail_async(subprocess, stdin_buf, data->io.cancellable,
                                        on_chat_communicate_complete, data);
}

static void
ai_opencode_client_chat_async(
    AiProvider          *provider,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    AiOpenCodeClient *self = AI_OPENCODE_CLIENT(provider);
    GTask *task;

    (void)tools;  /* Tools not yet supported via CLI */

    task = g_task_new(self, cancellable, callback, user_data);

	if (g_task_return_error_if_cancelled(task))
	{
		g_object_unref(task);
		return;
	}

    /*
     * argv and stdin are built on this thread; the files they name and
     * the executable lookup are done on a worker, and the spawn happens
     * in on_opencode_chat_prepared(), back on this context (VENTURE #291).
     */
    ai_cli_client_prepare_launch_async(AI_CLI_CLIENT(self), messages,
                                       system_prompt, max_tokens, FALSE,
                                       cancellable, on_opencode_chat_prepared,
                                       task);
}

static AiResponse *
ai_opencode_client_chat_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    GError *local_error = NULL;
    AiResponse *response;

    response = g_task_propagate_pointer(G_TASK(result), &local_error);
    if (response == NULL)
    {
        /* A usage limit, a 429 or a lapsed login, by the CLI's own words. */
        ai_cli_limit_reclassify(AI_CLI_CLIENT(provider), &local_error);
        g_propagate_error(error, local_error);
    }
    return response;
}

/* Models belong to the installed CLI and its configured providers. Static
 * header constants remain conveniences, never an availability catalogue. */
static void
oc_models_free(gpointer data)
{
	g_list_free_full(data, g_free);
}

static void
oc_models_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ChatAsyncData *data = user_data;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) lines = NULL;
	GList *models = NULL;
	gsize i;

	(void)source;
	if (!oc_io_finish(&data->io, result, &out, &err, &error))
		goto failed;
	if (!g_subprocess_get_successful(data->subprocess))
	{
		oc_exit_error(data->subprocess, out, err, &error);
		goto failed;
	}
	lines = g_strsplit(out != NULL ? out : "", "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *slash;
		g_strstrip(lines[i]);
		slash = strchr(lines[i], '/');
		/* Ignore plugin banners; retain exact provider/model identifiers. */
		if (slash == NULL || slash == lines[i] || slash[1] == '\0' ||
		    strpbrk(lines[i], " \t\r\033") != NULL)
			continue;
		if (g_list_find_custom(models, lines[i], (GCompareFunc)g_strcmp0) == NULL)
			models = g_list_prepend(models, g_strdup(lines[i]));
	}
	g_task_return_pointer(data->task, g_list_reverse(models), oc_models_free);
	chat_async_data_free(data);
	return;
failed:
	g_task_return_error(data->task, g_steal_pointer(&error));
	chat_async_data_free(data);
}

/* `opencode models [--pure]`.  argv[0] is a placeholder (VENTURE #322). */
static gchar **
build_models_argv(
	AiCliClient  *cli,
	gpointer      data,
	gchar       **out_stdin
){
	AiOpenCodeClient *self = data;
	g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);

	(void)cli;
	(void)out_stdin;

	g_ptr_array_add(args, g_strdup("opencode"));
	g_ptr_array_add(args, g_strdup("models"));
	if (self->pure)
		g_ptr_array_add(args, g_strdup("--pure"));
	g_ptr_array_add(args, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&args), FALSE);
}

static void
on_models_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ChatAsyncData *data = user_data;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;

	argv = ai_cli_client_prepare_launch_finish(AI_CLI_CLIENT(source), result,
						   NULL, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_task_return_error(data->task, g_steal_pointer(&error));
		chat_async_data_free(data);
		return;
	}
	if (argv != NULL)
		data->subprocess = ai_cli_client_spawn(AI_CLI_CLIENT(source),
			(const gchar *const *)argv,
			G_SUBPROCESS_FLAGS_STDIN_PIPE |
			G_SUBPROCESS_FLAGS_STDOUT_PIPE |
			G_SUBPROCESS_FLAGS_STDERR_PIPE,
			&error);
	if (data->subprocess == NULL)
	{
		if (error == NULL)
			g_set_error_literal(&error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
					    "opencode models: no command line");
		g_task_return_error(data->task, g_steal_pointer(&error));
		chat_async_data_free(data);
		return;
	}
	oc_io_start(&data->io, AI_CLI_CLIENT(data->client), data->subprocess,
		    data->task);
	ai_subprocess_communicate_tail_async(data->subprocess, NULL,
					     data->io.cancellable, oc_models_done,
					     data);
}

static void
ai_opencode_client_list_models_async(
	AiProvider *provider,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	AiOpenCodeClient *self = AI_OPENCODE_CLIENT(provider);
	g_autoptr(GTask) task = g_task_new(provider, cancellable, callback, user_data);
	ChatAsyncData *data;

	if (g_task_return_error_if_cancelled(task))
		return;
	data = g_slice_new0(ChatAsyncData);
	data->client = g_object_ref(self);
	data->task = g_steal_pointer(&task);
	ai_cli_client_prepare_argv_async(AI_CLI_CLIENT(self), build_models_argv,
					 self, cancellable, on_models_prepared,
					 data);
}

static GList *
ai_opencode_client_list_models_finish(
    AiProvider    *provider,
    GAsyncResult  *result,
    GError       **error
){
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
ai_opencode_client_provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = ai_opencode_client_get_provider_type;
    iface->get_name = ai_opencode_client_get_name;
    iface->get_default_model = ai_opencode_client_get_default_model;
    iface->chat_async = ai_opencode_client_chat_async;
    iface->chat_finish = ai_opencode_client_chat_finish;
    iface->list_models_async = ai_opencode_client_list_models_async;
    iface->list_models_finish = ai_opencode_client_list_models_finish;
}

/*
 * AiStreamable interface implementation
 *
 * The read loop lives in AiCliClient. All this client contributes is the
 * translation from its wire format into events -- the parse_stream_events
 * vfunc above. Spawning, line reading, signal emission, the deadline and
 * the response assembly are shared with every other CLI wrapper.
 */

static void
ai_opencode_client_chat_stream_async(
    AiStreamable        *streamable,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GList               *tools,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    (void)tools;  /* Tools not yet supported via CLI */

    ai_cli_client_stream_run_async(AI_CLI_CLIENT(streamable), messages,
                                   system_prompt, max_tokens,
                                   cancellable, callback, user_data);
}

static AiResponse *
ai_opencode_client_chat_stream_finish(
    AiStreamable  *streamable,
    GAsyncResult  *result,
    GError       **error
){
    return ai_cli_client_stream_run_finish(AI_CLI_CLIENT(streamable),
                                           result, error);
}

static void
ai_opencode_client_streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = ai_opencode_client_chat_stream_async;
    iface->chat_stream_finish = ai_opencode_client_chat_stream_finish;
}

/*
 * Public API
 */

/**
 * ai_opencode_client_new:
 *
 * Creates a new #AiOpenCodeClient.
 * The opencode CLI must be available in PATH or specified via
 * %OPENCODE_PATH environment variable.
 *
 * Returns: (transfer full): a new #AiOpenCodeClient
 */
AiOpenCodeClient *
ai_opencode_client_new(void)
{
    g_autoptr(AiOpenCodeClient) self = g_object_new(AI_TYPE_OPENCODE_CLIENT, NULL);

    return (AiOpenCodeClient *)g_steal_pointer(&self);
}

/**
 * ai_opencode_client_new_with_config:
 * @config: an #AiConfig
 *
 * Creates a new #AiOpenCodeClient with the specified configuration.
 *
 * Returns: (transfer full): a new #AiOpenCodeClient
 */
AiOpenCodeClient *
ai_opencode_client_new_with_config(AiConfig *config)
{
    g_autoptr(AiOpenCodeClient) self = g_object_new(AI_TYPE_OPENCODE_CLIENT,
                                                     "config", config,
                                                     NULL);

    return (AiOpenCodeClient *)g_steal_pointer(&self);
}

/**
 * ai_opencode_client_get_skip_permissions:
 * @self: an #AiOpenCodeClient
 *
 * Gets whether permission auto-approval is enabled.
 *
 * Returns: %TRUE if skip permissions is enabled
 */
gboolean
ai_opencode_client_get_skip_permissions(AiOpenCodeClient *self)
{
    g_return_val_if_fail(AI_IS_OPENCODE_CLIENT(self), FALSE);

    return self->skip_permissions;
}

/**
 * ai_opencode_client_set_skip_permissions:
 * @self: an #AiOpenCodeClient
 * @skip: whether to auto-approve all permission prompts
 *
 * Sets whether to answer OpenCode permission prompts through --auto.
 * Explicit denies in the CLI configuration or environment remain effective.
 */
void
ai_opencode_client_set_skip_permissions(
    AiOpenCodeClient *self,
    gboolean          skip
){
    g_return_if_fail(AI_IS_OPENCODE_CLIENT(self));

    if (self->skip_permissions != skip)
    {
        self->skip_permissions = skip;
        g_object_notify_by_pspec(G_OBJECT(self),
                                  oc_properties[PROP_SKIP_PERMISSIONS]);
    }
}
