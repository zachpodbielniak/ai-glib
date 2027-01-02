/*
 * ai-codex-cli-client.c - Codex provider: `codex exec --json` (the default
 * transport) or `codex app-server` JSON-RPC over stdio (opt-in, steerable)
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "config.h"
#include <string.h>
#include <math.h>
#include <glib/gstdio.h>
#include "model/ai-image-content.h"
#include "providers/ai-codex-cli-client.h"
#include "core/ai-cli-tools-off-private.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-config-text-private.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-cli-steer-private.h"
#include "core/ai-json-util.h"
#include "core/ai-steerable.h"
#include "core/ai-interactive.h"
#include "core/ai-error.h"
#include "core/ai-http-error.h"
#include "core/ai-event.h"
#include "core/ai-subprocess-util.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"

struct _AiCodexCliClient
{
    AiCliClient parent_instance;
    gchar *sandbox;
    gchar *additional_directories;
    gchar *profile;
    gchar *turn_system_prompt;
    gchar **mcp_overrides;
    gchar *last_error;
	GList *image_files;
    gboolean skip_permissions;
    gboolean continue_session;
    gboolean search;

	/* "exec" (default) or "app-server"; anything else fails closed. */
	gchar *transport;
	/* Where the threads' running totals outlive the process, or NULL. */
	gchar *usage_file;
	/* How long a turn/steer may wait for its JSON-RPC answer. */
	guint steer_timeout_ms;
	/* app-server: the plan of the run being started, until its channel
	 * takes it on the first line codex writes (see CodexRpc). */
	gpointer pending_rpc;
	/* tools-disabled: the model catalog a tool-free run is given. */
	AiCliToolsOff tools_off;
	/* app-server: keep the process for the next turn, and for how long. */
	gboolean keep_process;
	guint keep_process_idle_ms;
};

static void provider_init(AiProviderInterface *iface);
static void streamable_init(AiStreamableInterface *iface);
static void steerable_init(AiSteerableInterface *iface);
static void interactive_init(AiInteractiveInterface *iface);
G_DEFINE_TYPE_WITH_CODE(AiCodexCliClient, ai_codex_cli_client, AI_TYPE_CLI_CLIENT,
    G_IMPLEMENT_INTERFACE(AI_TYPE_PROVIDER, provider_init)
    G_IMPLEMENT_INTERFACE(AI_TYPE_STREAMABLE, streamable_init)
    G_IMPLEMENT_INTERFACE(AI_TYPE_STEERABLE, steerable_init)
    G_IMPLEMENT_INTERFACE(AI_TYPE_INTERACTIVE, interactive_init))

enum { PROP_0, PROP_SANDBOX, PROP_SKIP_PERMISSIONS, PROP_CONTINUE_SESSION,
       PROP_ADDITIONAL_DIRECTORIES, PROP_PROFILE, PROP_SEARCH, PROP_TRANSPORT,
       PROP_USAGE_FILE,
       PROP_STEER_TIMEOUT_MS, PROP_KEEP_PROCESS, PROP_KEEP_PROCESS_IDLE_MS,
       N_PROPS };
static GParamSpec *properties[N_PROPS];

/* Default wait for app-server's answer to a turn/steer request. */
#define CODEX_STEER_TIMEOUT_MS_DEFAULT (10000)

/* How long a kept app-server waits for another turn: claude-code's figure. */
#define CODEX_KEEP_PROCESS_IDLE_MS (300000)

static void codex_rpc_free(gpointer data);
static gboolean parse_app_server_line(AiCodexCliClient *self, const gchar *line,
                                      AiResponse *response, GPtrArray *events,
                                      GError **error);

/*
 * codex_uses_app_server:
 * @self: a Codex client
 *
 * Whether runs go through `codex app-server` rather than `codex exec`.
 * An unknown transport string is neither; build_argv() refuses it.
 *
 * Returns: %TRUE for the app-server transport
 */
static gboolean
codex_uses_app_server(AiCodexCliClient *self)
{
	return g_strcmp0(self->transport, AI_CODEX_CLI_TRANSPORT_APP_SERVER) == 0;
}

/*
 * codex_set_transport:
 * @self: a Codex client
 * @transport: (nullable): "exec", "app-server", or NULL for "exec"
 *
 * Stores the transport and tells the shared stream reader whether this
 * client's runs keep stdin open.  app-server always needs it open -- the
 * handshake answers arrive after the first write -- and that open pipe
 * is also what turn/steer is written into.
 */
static void
codex_set_transport(AiCodexCliClient *self, const gchar *transport)
{
	g_free(self->transport);
	self->transport = g_strdup(transport != NULL ? transport
	                                             : AI_CODEX_CLI_TRANSPORT_EXEC);
	ai_cli_steer_set_open_input(AI_CLI_CLIENT(self), codex_uses_app_server(self));
}

static void
get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
    AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(object);
    switch (id)
    {
        case PROP_SANDBOX: g_value_set_string(value, self->sandbox); break;
        case PROP_ADDITIONAL_DIRECTORIES: g_value_set_string(value, self->additional_directories); break;
        case PROP_PROFILE: g_value_set_string(value, self->profile); break;
        case PROP_SKIP_PERMISSIONS: g_value_set_boolean(value, self->skip_permissions); break;
        case PROP_CONTINUE_SESSION: g_value_set_boolean(value, self->continue_session); break;
        case PROP_SEARCH: g_value_set_boolean(value, self->search); break;
        case PROP_TRANSPORT: g_value_set_string(value, self->transport); break;
        case PROP_USAGE_FILE: g_value_set_string(value, self->usage_file); break;
        case PROP_STEER_TIMEOUT_MS: g_value_set_uint(value, self->steer_timeout_ms); break;
        case PROP_KEEP_PROCESS: g_value_set_boolean(value, self->keep_process); break;
        case PROP_KEEP_PROCESS_IDLE_MS: g_value_set_uint(value, self->keep_process_idle_ms); break;
        default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
    }
}

static void
set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
    AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(object);
    switch (id)
    {
        case PROP_SANDBOX:
            g_free(self->sandbox); self->sandbox = g_value_dup_string(value); break;
        case PROP_ADDITIONAL_DIRECTORIES:
            g_free(self->additional_directories); self->additional_directories = g_value_dup_string(value); break;
        case PROP_PROFILE:
            g_free(self->profile); self->profile = g_value_dup_string(value); break;
        case PROP_SKIP_PERMISSIONS: self->skip_permissions = g_value_get_boolean(value); break;
        case PROP_CONTINUE_SESSION: self->continue_session = g_value_get_boolean(value); break;
        case PROP_SEARCH: self->search = g_value_get_boolean(value); break;
        case PROP_TRANSPORT: codex_set_transport(self, g_value_get_string(value)); break;
        case PROP_USAGE_FILE:
            g_free(self->usage_file); self->usage_file = g_value_dup_string(value); break;
        case PROP_STEER_TIMEOUT_MS: self->steer_timeout_ms = g_value_get_uint(value); break;
        case PROP_KEEP_PROCESS:
            self->keep_process = g_value_get_boolean(value);
            if (!self->keep_process)
                ai_cli_client_keep_process(AI_CLI_CLIENT(self), NULL, 0);
            break;
        case PROP_KEEP_PROCESS_IDLE_MS: self->keep_process_idle_ms = g_value_get_uint(value); break;
        default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
    }
}

static gchar *
get_executable(AiCliClient *client)
{
    const gchar *path = g_getenv("CODEX_PATH");
    (void)client;
    return g_strdup(path != NULL && path[0] != '\0' ? path : "codex");
}

static void
arg(GPtrArray *args, const gchar *value)
{
    g_ptr_array_add(args, g_strdup(value));
}

/* Codex accepts local paths, not inline bytes. Own private copies until the
 * next invocation or finalization, including failed and cancelled turns.
 * Removed through ai_cli_client_retire_path(): inside an asynchronous
 * launch the launch's worker unlinks them, not the caller's thread
 * (VENTURE #291); a placeholder left by a cancelled launch is skipped. */
static void
clear_image_files(AiCodexCliClient *self)
{
	GList *l;

	for (l = self->image_files; l != NULL; l = l->next)
		ai_cli_client_retire_path(AI_CLI_CLIENT(self), l->data);
	g_clear_list(&self->image_files, g_free);
}

static void codex_rpc_resolve_image(gpointer rpc, const gchar *word,
                                    const gchar *path);

/*
 * on_image_spilled:
 *
 * An image file is written.  On a synchronous launch @word is the path
 * and write_image_files() keeps it itself.  On an asynchronous one
 * image_files holds the placeholder, and so may the app-server turn
 * already planned from it (build_stdin runs before the files exist):
 * both get the path.  A placeholder no longer in the list belongs to a
 * turn a later one replaced; its file is removed off this thread.
 */
static void
on_image_spilled(AiCliClient *client, const gchar *word, const gchar *path,
                 gpointer user_data)
{
	AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
	GList *l;

	(void)user_data;

	if (g_strcmp0(word, path) == 0)
		return;
	for (l = self->image_files; l != NULL; l = l->next)
		if (g_strcmp0(l->data, word) == 0)
			break;
	if (l == NULL)
	{
		ai_cli_unlink_in_background(path);
		return;
	}
	g_free(l->data);
	l->data = g_strdup(path);
	if (self->pending_rpc != NULL)
		codex_rpc_resolve_image(self->pending_rpc, word, path);
}

/*
 * write_image_files:
 * @self: a Codex client
 * @messages: (element-type AiMessage): the conversation
 *
 * Asks for every image of the turn as a private file (0600), in order,
 * and keeps the paths in self->image_files.  exec passes them as
 * --image; the app-server transport as localImage inputs of turn/start.
 * The files are written by ai_cli_client_spill(): at once on a
 * synchronous launch, on a worker before the spawn on an asynchronous
 * one, where image_files holds placeholders until on_image_spilled().
 *
 * Returns: %FALSE when a file could not be written (none are left)
 */
static gboolean
write_image_files(AiCodexCliClient *self, GList *messages)
{
	GList *l;
	GList *b;

	clear_image_files(self);
	messages = ai_cli_client_messages_for_images(AI_CLI_CLIENT(self), messages);
	if (!ai_cli_messages_have_images(messages)) return TRUE;
	for (l = messages; l != NULL; l = l->next)
	{
		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
		{
			AiImage *image;
			GBytes *bytes;
			const gchar *mime;
			const gchar *suffix;
			g_autofree gchar *tmpl = NULL;
			g_autoptr(GError) error = NULL;
			gchar *word;

			if (!AI_IS_IMAGE_CONTENT(b->data)) continue;
			image = ai_image_content_get_image(AI_IMAGE_CONTENT(b->data));
			bytes = ai_image_get_bytes(image);
			mime = ai_image_get_mime_type(image);
			suffix = g_strcmp0(mime, "image/jpeg") == 0 ? "jpg" :
			         g_strcmp0(mime, "image/webp") == 0 ? "webp" :
			         g_strcmp0(mime, "image/gif") == 0 ? "gif" : "png";
			tmpl = g_strdup_printf("ai-glib-codex-image-XXXXXX.%s", suffix);
			word = ai_cli_client_spill(AI_CLI_CLIENT(self), tmpl, bytes,
			                           on_image_spilled, NULL, &error);
			if (word == NULL)
			{
				g_message("codex: could not write an image: %s", error->message);
				clear_image_files(self);
				return FALSE;
			}
			self->image_files = g_list_append(self->image_files, word);
		}
	}
	return TRUE;
}

static gboolean
append_image_files(AiCodexCliClient *self, GList *messages, GPtrArray *args)
{
	GList *l;

	if (!write_image_files(self, messages)) return FALSE;
	for (l = self->image_files; l != NULL; l = l->next)
	{
		arg(args, "--image");
		arg(args, l->data);
	}
	return TRUE;
}

/*
 * codex_policy_valid:
 * @self: a Codex client
 *
 * The sandbox/bypass checks both transports make before launching.
 * Invalid policy must fail closed, including when set through GObject.
 *
 * Returns: whether the sandbox and skip-permissions settings are usable
 */
static gboolean
codex_policy_valid(AiCodexCliClient *self)
{
	if (self->sandbox != NULL &&
	    g_strcmp0(self->sandbox, "read-only") != 0 &&
	    g_strcmp0(self->sandbox, "workspace-write") != 0 &&
	    g_strcmp0(self->sandbox, "danger-full-access") != 0)
		return FALSE;
	if (self->skip_permissions && self->sandbox != NULL &&
	    g_strcmp0(self->sandbox, "danger-full-access") != 0)
		return FALSE;
	return TRUE;
}

/* Known values only: the effort becomes TOML (exec) or a protocol enum. */
static gboolean
codex_effort_valid(const gchar *effort)
{
	const gchar *valid[] = { "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra", NULL };

	return effort == NULL || *effort == '\0' || g_strv_contains(valid, effort);
}

/*
 * What a tools-off run turns off by name.  The model catalog below takes
 * away the shell, apply_patch, code mode, search and sub-agents; these are
 * the tools codex adds whatever the catalog says.  codex refuses to start
 * on a name it does not know, so a release that renames one fails the run
 * instead of quietly offering the tool again.
 */
static const gchar * const codex_no_tools_features[] = {
	"shell_tool", "unified_exec", "view_image", "goals", "apps", "plugins",
	"multi_agent", "image_generation", "browser_use", "computer_use",
	"hooks", "tool_suggest", "sleep_tool", "code_mode_host"
};

static const gchar * const codex_no_tools_config[] = {
	"tools.experimental_request_user_input.enabled=false",
	"tools.update_plan.enabled=false",
	/* No AGENTS.md: a text-only run reads nothing from the machine. */
	"project_doc_max_bytes=0"
};

/*
 * codex_no_tools_catalog:
 * @model: the model the run asks for
 *
 * A model catalog with one entry, for @model, that has no tool.
 *
 * codex takes a model's tools from its catalog entry, and gives a model it
 * has no entry for its *fallback* entry, which has a shell.  So the entry
 * is always written for the exact model asked for, never looked up.
 *
 * Returns: (transfer full): the catalog, as JSON
 */
static gchar *
codex_no_tools_catalog(const gchar *model)
{
	const gchar *efforts[] = { "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra" };
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "models");
	json_builder_begin_array(b);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "slug");
	json_builder_add_string_value(b, model);
	json_builder_set_member_name(b, "display_name");
	json_builder_add_string_value(b, model);
	json_builder_set_member_name(b, "supported_reasoning_levels");
	json_builder_begin_array(b);
	for (i = 0; i < G_N_ELEMENTS(efforts); i++)
	{
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "effort");
		json_builder_add_string_value(b, efforts[i]);
		json_builder_set_member_name(b, "description");
		json_builder_add_string_value(b, efforts[i]);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "supports_reasoning_summaries");
	json_builder_add_boolean_value(b, TRUE);
	/* The tools, all of them absent. */
	json_builder_set_member_name(b, "shell_type");
	json_builder_add_string_value(b, "disabled");
	json_builder_set_member_name(b, "apply_patch_tool_type");
	json_builder_add_null_value(b);
	json_builder_set_member_name(b, "tool_mode");
	json_builder_add_null_value(b);
	json_builder_set_member_name(b, "multi_agent_version");
	json_builder_add_null_value(b);
	json_builder_set_member_name(b, "supports_search_tool");
	json_builder_add_boolean_value(b, FALSE);
	json_builder_set_member_name(b, "node_repl_disabled");
	json_builder_add_boolean_value(b, TRUE);
	json_builder_set_member_name(b, "experimental_supported_tools");
	json_builder_begin_array(b);
	json_builder_end_array(b);
	json_builder_set_member_name(b, "visibility");
	json_builder_add_string_value(b, "list");
	json_builder_set_member_name(b, "supported_in_api");
	json_builder_add_boolean_value(b, TRUE);
	json_builder_set_member_name(b, "priority");
	json_builder_add_int_value(b, 1);
	json_builder_set_member_name(b, "support_verbosity");
	json_builder_add_boolean_value(b, FALSE);
	json_builder_set_member_name(b, "truncation_policy");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "mode");
	json_builder_add_string_value(b, "tokens");
	json_builder_set_member_name(b, "limit");
	json_builder_add_int_value(b, 10000);
	json_builder_end_object(b);
	json_builder_set_member_name(b, "base_instructions");
	json_builder_add_string_value(b,
		"You are in a text-only conversation. You have no tools and no "
		"access to any file, command or network. Answer in plain text.");
	json_builder_end_object(b);
	json_builder_end_array(b);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return json_to_string(root, FALSE);
}

/*
 * The flags of a tools-off exec run (#AiCliClient:tools-disabled).
 *
 * Returns: %FALSE when the catalog could not be written, and then nothing
 *   may be started
 */
static gboolean
append_no_tools_args(AiCodexCliClient *self, GPtrArray *args)
{
	const gchar *model = ai_cli_client_get_model(AI_CLI_CLIENT(self));
	g_autofree gchar *catalog = NULL;
	g_autofree gchar *quoted = NULL;
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);
	g_autoptr(GError) error = NULL;
	guint i;

	if (model == NULL || *model == '\0')
		return FALSE;
	catalog = codex_no_tools_catalog(model);
	if (!ai_cli_tools_off_prepare(&self->tools_off, NULL, ".json", &error) ||
	    !ai_cli_tools_off_write(&self->tools_off, catalog, &error))
	{
		g_warning("codex: no tool-free model catalog: %s", error->message);
		return FALSE;
	}

	arg(args, "--ignore-user-config");
	arg(args, "--web-search"); arg(args, "disabled");
	/* A JSON string is a TOML basic string for any path. */
	json_node_set_string(node, self->tools_off.file);
	quoted = json_to_string(node, FALSE);
	arg(args, "-c");
	g_ptr_array_add(args, g_strconcat("model_catalog_json=", quoted, NULL));
	for (i = 0; i < G_N_ELEMENTS(codex_no_tools_config); i++)
	{ arg(args, "-c"); arg(args, codex_no_tools_config[i]); }
	for (i = 0; i < G_N_ELEMENTS(codex_no_tools_features); i++)
	{ arg(args, "--disable"); arg(args, codex_no_tools_features[i]); }
	return TRUE;
}

/* A TOML basic string.  JSON's escapes are TOML's, but for "\/". */
static gchar *
codex_toml_string(const gchar *text)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);
	g_autofree gchar *json = NULL;
	g_auto(GStrv) parts = NULL;

	json_node_set_string(node, text);
	json = json_to_string(node, FALSE);
	parts = g_strsplit(json, "\\/", -1);
	return g_strjoinv("/", parts);
}

/* The MCP servers codex's own @file declares, added to @names. */
static gboolean
codex_config_servers(const gchar *file, GPtrArray *names)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (!g_file_get_contents(file, &text, NULL, &error))
	{
		if (g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			return TRUE;
	}
	else
		found = ai_config_toml_names(text, "mcp_servers", &error);
	if (found == NULL)
	{
		g_warning("codex: %s: its MCP servers cannot be left out: %s", file,
		          error->message);
		return FALSE;
	}
	for (i = 0; i < found->len; i++)
	{
		if (!g_ptr_array_find_with_equal_func(names, g_ptr_array_index(found, i),
		                                      g_str_equal, NULL))
			g_ptr_array_add(names, g_strdup(g_ptr_array_index(found, i)));
	}
	return TRUE;
}

/*
 * append_exclusive_mcp_args:
 *
 * With #AiCliClient:exclusive-mcp-config, codex's own MCP servers left
 * out: each one its config.toml (and the profile's file) declares is
 * switched off by name, since codex merges a -c table over the file's and
 * has no way to replace it, and the working directory is marked untrusted,
 * which is what makes codex skip a project's .codex/config.toml.  Both are
 * inline tables: a -c key is split at every dot, quoted or not.  Checked
 * against codex 0.171.0-alpha.13.2.
 *
 * Emitted before the granted servers.  One that shares a name with one of
 * the user's is left on: the grant's command and arguments replace it.
 *
 * Returns: %FALSE to fail closed
 */
static gboolean
append_exclusive_mcp_args(AiCodexCliClient *self, GPtrArray *args)
{
	AiCliClient *client = AI_CLI_CLIENT(self);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GString) table = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *config = NULL;
	const gchar *env;
	const gchar *cwd;
	guint i;

	if (ai_cli_client_get_exclusive_mcp_config(client) == NULL)
		return TRUE;

	/* The home this codex will read, or the servers named are not its. */
	env = ai_cli_client_lookup_env(client, "CODEX_HOME");
	if (env != NULL && *env != '\0')
		home = g_strdup(env);
	else
	{
		g_autofree gchar *user_home = ai_cli_client_dup_home_internal(client);

		home = g_build_filename(user_home, ".codex", NULL);
	}
	config = g_build_filename(home, "config.toml", NULL);
	if (!codex_config_servers(config, names))
		return FALSE;
	if (self->profile != NULL && *self->profile != '\0')
	{
		g_autofree gchar *base = g_strconcat(self->profile, ".config.toml", NULL);
		g_autofree gchar *file = g_build_filename(home, base, NULL);

		if (!codex_config_servers(file, names))
			return FALSE;
	}

	if (names->len > 0)
	{
		table = g_string_new("mcp_servers={");
		for (i = 0; i < names->len; i++)
		{
			const gchar *name = g_ptr_array_index(names, i);
			g_autofree gchar *quoted = codex_toml_string(name);
			g_autofree gchar *ours = g_strconcat("mcp_servers.", name, ".", NULL);
			gboolean granted = FALSE;
			guint j;

			/* A granted server of the same name is this run's. */
			for (j = 0; self->mcp_overrides != NULL &&
			            self->mcp_overrides[j] != NULL; j++)
				granted |= g_str_has_prefix(self->mcp_overrides[j], ours);
			g_string_append_printf(table, "%s%s={enabled=%s}",
			                       i > 0 ? "," : "", quoted,
			                       granted ? "true" : "false");
		}
		g_string_append_c(table, '}');
		arg(args, "-c");
		arg(args, table->str);
	}

	/* The folder, and the repository it is in: either may be the one the
	 * user trusted. */
	cwd = ai_cli_client_get_working_directory(client);
	{
		g_autofree gchar *dir = g_canonicalize_filename(
			cwd != NULL && *cwd != '\0' ? cwd : ".", NULL);
		g_autoptr(GString) projects = g_string_new("projects={");
		gboolean first = TRUE;

		for (;;)
		{
			g_autofree gchar *git = g_build_filename(dir, ".git", NULL);
			gchar *up;

			if (first || g_file_test(git, G_FILE_TEST_EXISTS))
			{
				g_autofree gchar *quoted = codex_toml_string(dir);

				g_string_append_printf(projects, "%s%s={trust_level=\"untrusted\"}",
				                       first ? "" : ",", quoted);
				first = FALSE;
			}
			up = g_path_get_dirname(dir);
			if (g_str_equal(up, dir))
			{
				g_free(up);
				break;
			}
			g_free(dir);
			dir = up;
		}
		g_string_append_c(projects, '}');
		arg(args, "-c");
		arg(args, projects->str);
	}
	return TRUE;
}

static gchar **build_app_server_argv(AiCodexCliClient *self, const gchar *system_prompt);

static gchar **
build_argv(AiCliClient *client, GList *messages, const gchar *system_prompt,
           gint max_tokens, gboolean streaming)
{
    AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
    g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);
    const gchar *session = ai_cli_client_get_session_id(client);
    const gchar *effort = ai_cli_client_get_effort_level(client);
    gboolean persist = ai_cli_client_get_session_persistence(client);
    gboolean resume = persist && ((session != NULL && *session) || self->continue_session);
    gboolean no_tools = ai_cli_client_get_tools_disabled(client);
    (void)messages; (void)max_tokens; (void)streaming;

    /* Invalid policy must fail closed, including when set through GObject. */
    if (!codex_policy_valid(self))
        return NULL;
    if (codex_uses_app_server(self))
    {
        /* Only exec's tools-off flags were checked; app-server is refused. */
        if (no_tools) return NULL;
        if (!write_image_files(self, messages)) return NULL;
        return build_app_server_argv(self, system_prompt);
    }
    if (g_strcmp0(self->transport, AI_CODEX_CLI_TRANSPORT_EXEC) != 0)
        return NULL;

    g_free(self->turn_system_prompt);
    self->turn_system_prompt = g_strdup(system_prompt);
    arg(args, "codex");
    /* Global flags precede exec; exec-only flags precede resume. */
    arg(args, "--ask-for-approval"); arg(args, "never");
    if (self->search && !no_tools) arg(args, "--search");
    if (self->profile != NULL && *self->profile && !no_tools)
    { arg(args, "--profile"); arg(args, self->profile); }
    arg(args, "exec");
    if (!no_tools && !append_exclusive_mcp_args(self, args)) return NULL;
    if (self->mcp_overrides != NULL && !no_tools)
    {
        guint i;
        /* Keep all -c overrides at exec scope. Codex's subcommand parser
         * replaces parent -c values when exec has its own effort override. */
        for (i = 0; self->mcp_overrides[i] != NULL; i++)
        { arg(args, "-c"); arg(args, self->mcp_overrides[i]); }
    }
    arg(args, "--json");
    arg(args, "--skip-git-repo-check");
    if (no_tools)
    {
        /* Belt and braces: nothing is left that a sandbox would hold. */
        arg(args, "--sandbox"); arg(args, "read-only");
        if (!append_no_tools_args(self, args)) return NULL;
    }
    else if (self->skip_permissions)
        arg(args, "--dangerously-bypass-approvals-and-sandbox");
    else
    {
        arg(args, "--sandbox");
        arg(args, self->sandbox != NULL ? self->sandbox : "read-only");
    }
    if (!persist) arg(args, "--ephemeral");
    arg(args, "--model"); arg(args, ai_cli_client_get_model(client));
    if (effort != NULL && *effort)
    {
        /* Known values only: this value is TOML, not a shell argument. */
        if (!codex_effort_valid(effort)) return NULL;
        arg(args, "-c");
        g_ptr_array_add(args, g_strdup_printf("model_reasoning_effort=\"%s\"", effort));
    }
    if (self->additional_directories != NULL && !no_tools)
    {
        g_auto(GStrv) dirs = g_strsplit(self->additional_directories, ",", -1);
        guint i;
        for (i = 0; dirs[i] != NULL; i++)
        {
            g_strstrip(dirs[i]);
            if (*dirs[i]) { arg(args, "--add-dir"); arg(args, dirs[i]); }
        }
    }
    if (resume)
    {
        arg(args, "resume");
        if (session != NULL && *session) arg(args, session);
        else arg(args, "--last");
    }
    if (!append_image_files(self, messages, args)) return NULL;
    arg(args, "-");
    g_ptr_array_add(args, NULL);
    return (gchar **)g_ptr_array_free(g_steal_pointer(&args), FALSE);
}

/*
 * codex_prompt_text:
 * @client: a Codex client
 * @messages: (element-type AiMessage): the conversation
 *
 * The turn's prompt, as both transports send it: the system prompt in a
 * <system> block when this is not a resumed native thread, then the
 * projected conversation.
 *
 * Returns: (transfer full): the prompt
 */
static gchar *
codex_prompt_text(AiCliClient *client, GList *messages)
{
    AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
    GString *prompt = g_string_new(NULL);
    const gchar *system = self->turn_system_prompt;
    const gchar *session = ai_cli_client_get_session_id(client);
    GList *l;
    if (system == NULL) system = ai_cli_client_get_system_prompt(client);
    if (system != NULL && *system &&
        (self->mcp_overrides != NULL || !ai_cli_client_get_session_persistence(client) ||
         ((session == NULL || !*session) && !self->continue_session)))
        g_string_append_printf(prompt, "<system>\n%s\n</system>\n\n", system);
    messages = ai_cli_client_messages_for_prompt(client, messages);
    for (l = messages; l != NULL; l = l->next)
    {
        g_autofree gchar *text = ai_cli_client_project_multimodal_message(l->data);
        if (text != NULL && *text)
        {
            if (prompt->len > 0) g_string_append(prompt, "\n\n");
            g_string_append(prompt, text);
        }
    }
    return g_string_free(prompt, FALSE);
}

static gchar *build_app_server_stdin(AiCodexCliClient *self, gchar *prompt);

static gchar *
build_stdin(AiCliClient *client, GList *messages)
{
    gchar *prompt = codex_prompt_text(client, messages);

    /* app-server: the first write is initialize; the prompt waits for turn/start. */
    if (codex_uses_app_server(AI_CODEX_CLI_CLIENT(client)))
        return build_app_server_stdin(AI_CODEX_CLI_CLIENT(client), prompt);
    return prompt;
}

/* Clamp before converting floating-point counters to an integer. */
static gint
usage_tokens(JsonObject *usage, const gchar *name)
{
    gdouble count = ai_json_get_double(usage, name, 0);
    if (isnan(count) || count <= 0) return 0;
    if (count >= G_MAXINT) return G_MAXINT;
    return (gint)count;
}

/*
 * Codex exec reports token counts and no USD. That table is the
 * registration: a model with no row stays unpriced (-1), never $0.
 * Rates are dollars per million tokens; one token at $N/Mtok is
 * exactly N micro-dollars, so the product is the cost with no float.
 *
 * Codex's input count *includes* its cached input (exec's
 * cached_input_tokens, app-server's cachedInputTokens), and cached
 * input is billed at its own rate -- gpt-6-astra's is $1/MTok, a tenth
 * of fresh input (OpenAI's pricing page, Flagship models, standard
 * tier).  Pricing every input token at the fresh rate overstated a turn
 * with a warm context by up to ten times its input cost (VENTURE #833).
 *
 * A request with more than long_threshold input tokens, cached input
 * included, is priced at the long-context rates, for all of its input
 * and output: "Above 272,000 input tokens, Long rates apply to all input
 * and output tokens in that request" (OpenAI pricing page; the model page
 * gives the same as 2x input and cache rates, 1.5x output).  The rule is
 * per *request*, and that decides what each protocol can be priced at
 * (VENTURE #838): see codex_cost_micros().
 */
typedef struct
{
    const gchar *model;
    gint64       input_per_mtok;
    gint64       cached_input_per_mtok;
    gint64       output_per_mtok;
    gint64       long_threshold;          /* input tokens; 0 means no long tier */
    gint64       long_input_per_mtok;
    gint64       long_cached_input_per_mtok;
    gint64       long_output_per_mtok;
} CodexPrice;

static const CodexPrice CODEX_PRICES[] = {
    { AI_CODEX_CLI_MODEL_GPT_6_ASTRA, 10, 1, 50, 272000, 20, 2, 75 },
};

/*
 * The cost of usage codex reported, or -1.
 *
 * @input_tokens is codex's input count, cached included; @cached_tokens
 * is the cached part of it (clamped to it, so a malformed line cannot
 * make the fresh part negative).  @one_request says the counts are one
 * model request's (app-server's per-response "last" figures), so the
 * long-context rule can be applied to them.
 *
 * Without @one_request they are a turn's sum over every request it made
 * (the difference exec's turn.completed makes, see codex_run_usage()).  A
 * sum no larger than the threshold has no request above it, so it is
 * priced exactly at the base rates.  A larger sum cannot be priced: it may be several short requests or one long one,
 * and the two differ by up to 2x.  That is -1, unknown, rather than a
 * figure that is wrong in a direction nobody can tell (VENTURE #838).
 */
static gint64
codex_cost_micros(const gchar *model, gint input_tokens, gint cached_tokens,
                  gint output_tokens, gboolean one_request)
{
    guint i;
    gint cached = CLAMP(cached_tokens, 0, MAX(input_tokens, 0));

    if (model == NULL || *model == '\0')
        return -1;
    for (i = 0; i < G_N_ELEMENTS(CODEX_PRICES); i++)
    {
        const CodexPrice *p = &CODEX_PRICES[i];
        gboolean is_long;

        if (g_ascii_strcasecmp(p->model, model) != 0)
            continue;
        is_long = p->long_threshold > 0 && (gint64)input_tokens > p->long_threshold;
        if (is_long && !one_request)
            return -1;
        if (is_long)
            return (gint64)(input_tokens - cached) * p->long_input_per_mtok
                 + (gint64)cached * p->long_cached_input_per_mtok
                 + (gint64)output_tokens * p->long_output_per_mtok;
        return (gint64)(input_tokens - cached) * p->input_per_mtok
             + (gint64)cached * p->cached_input_per_mtok
             + (gint64)output_tokens * p->output_per_mtok;
    }
    return -1;
}

/* What codex counted, as it counts it: input includes the cached part. */
typedef struct
{
	gint input;
	gint cached;
	gint cache_write;
	gint output;
} CodexTokens;

/*
 * What exec has reported for each thread so far.
 *
 * turn.completed carries the thread's running total, not the turn's own
 * figures (codex 0.171.0-alpha.13.2: requests of 700, 1100 and 1300 input
 * tokens in three resumed turns are reported as 700, 1800 and 3100), so a
 * turn's usage is the difference from the last one.  Kept by thread and
 * for the process rather than on the client, because a host rebuilds its
 * client between two turns of one conversation -- and in
 * #AiCodexCliClient:usage-file, when there is one, because a host restarts.
 *
 * Read and written under the lock: two clients may run at once.
 */
G_LOCK_DEFINE_STATIC(codex_totals);
static GHashTable *codex_totals;        /* thread id -> CodexTokens */

/* One run's thread and what had been counted when it began, on its
 * response, which is the one object that is per run. */
typedef struct
{
	gchar       *thread;
	CodexTokens  before;
	gboolean     known;
} CodexRunBase;

static void
codex_run_base_free(gpointer data)
{
	CodexRunBase *base = data;

	g_free(base->thread);
	g_free(base);
}

/* How many threads a usage file remembers: the ones used last. */
#define CODEX_USAGE_FILE_MAX_THREADS 500
#define CODEX_USAGE_FILE_MAX_BYTES (1024 * 1024)

/* The file's threads.  Missing or damaged is empty: what it would have
 * said is then unknown, as without a file. */
static JsonObject *
codex_usage_file_read(const gchar *path)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	JsonObject *threads;
	GStatBuf st;
	gsize length = 0;

	if (g_stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size > CODEX_USAGE_FILE_MAX_BYTES ||
	    !g_file_get_contents(path, &text, &length, NULL) ||
	    !json_parser_load_from_data(parser, text, (gssize)length, NULL))
		return json_object_new();
	threads = ai_json_get_object(ai_json_root_object(parser), "threads");
	return threads != NULL ? json_object_ref(threads) : json_object_new();
}

/* A count of the file's, 0 when it is not there.  %FALSE for what this
 * library never writes: read as 0, it would book the whole thread. */
static gboolean
codex_usage_file_tokens(JsonObject *entry, const gchar *name, gint *count)
{
	JsonNode *node = json_object_get_member(entry, name);
	gint64 value;

	*count = 0;
	if (node == NULL)
		return TRUE;
	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_INT64)
		return FALSE;
	value = json_node_get_int(node);
	if (value < 0 || value > G_MAXINT)
		return FALSE;
	*count = (gint)value;
	return TRUE;
}

/* What @path has for @thread.  Called with the lock held. */
static gboolean
codex_usage_file_lookup(const gchar *path, const gchar *thread, CodexTokens *total)
{
	g_autoptr(JsonObject) threads = codex_usage_file_read(path);
	JsonObject *entry = ai_json_get_object(threads, thread);

	if (entry == NULL || !json_object_has_member(entry, "input_tokens") ||
	    !json_object_has_member(entry, "output_tokens"))
		return FALSE;
	return codex_usage_file_tokens(entry, "input_tokens", &total->input) &&
	       codex_usage_file_tokens(entry, "output_tokens", &total->output) &&
	       codex_usage_file_tokens(entry, "cached_input_tokens", &total->cached) &&
	       codex_usage_file_tokens(entry, "cache_write_input_tokens",
	                               &total->cache_write);
}

/* The thread @threads was told of longest ago. */
static const gchar *
codex_usage_file_oldest(JsonObject *threads)
{
	JsonObjectIter iter;
	const gchar *name;
	const gchar *oldest = NULL;
	gint64 oldest_at = G_MAXINT64;

	json_object_iter_init(&iter, threads);
	while (json_object_iter_next(&iter, &name, NULL))
	{
		JsonObject *entry = ai_json_get_object(threads, name);
		gint64 at = entry != NULL ? ai_json_get_int(entry, "at", 0) : -1;

		if (oldest == NULL || at < oldest_at)
		{
			oldest = name;
			oldest_at = at;
		}
	}
	return oldest;
}

/* Writes @total for @thread to @path, whole or not at all.  Called with the
 * lock held: two clients of one process share a file. */
static void
codex_usage_file_store(const gchar *path, const gchar *thread, const CodexTokens *total)
{
	g_autoptr(JsonObject) threads = codex_usage_file_read(path);
	g_autoptr(JsonObject) root = json_object_new();
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *entry = json_object_new();

	json_object_set_int_member(entry, "input_tokens", total->input);
	json_object_set_int_member(entry, "cached_input_tokens", total->cached);
	json_object_set_int_member(entry, "cache_write_input_tokens", total->cache_write);
	json_object_set_int_member(entry, "output_tokens", total->output);
	json_object_set_int_member(entry, "at", g_get_real_time() / G_USEC_PER_SEC);
	json_object_set_object_member(threads, thread, entry);
	while (json_object_get_size(threads) > CODEX_USAGE_FILE_MAX_THREADS)
	{
		g_autofree gchar *oldest = g_strdup(codex_usage_file_oldest(threads));

		json_object_remove_member(threads, oldest);
	}

	json_object_set_object_member(root, "threads", json_object_ref(threads));
	json_node_set_object(node, root);
	text = json_to_string(node, FALSE);
	if (!g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT,
	                              0600, &error))
		g_message("codex: the thread's token total was not kept: %s",
		          error->message);
}

static void
codex_totals_store(AiCodexCliClient *self, const gchar *thread, const CodexTokens *total)
{
	G_LOCK(codex_totals);
	if (self->usage_file != NULL && *self->usage_file != '\0')
		codex_usage_file_store(self->usage_file, thread, total);
	if (codex_totals == NULL)
		codex_totals = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_replace(codex_totals, g_strdup(thread),
	                     g_memdup2(total, sizeof *total));
	G_UNLOCK(codex_totals);
}

/*
 * thread.started: a new thread has counted nothing.  One that was resumed
 * has the total its last turn ended on, here or in the usage file, and when
 * there is none -- no such file, a thread begun elsewhere -- this turn's
 * share of the next total cannot be told.
 */
static void
codex_run_begin(AiCodexCliClient *self, AiResponse *response, const gchar *thread, gboolean resumed)
{
	static const CodexTokens nothing = { 0, 0, 0, 0 };
	CodexRunBase *base;

	if (response == NULL)
		return;
	base = g_new0(CodexRunBase, 1);
	base->thread = g_strdup(thread);
	base->known = !resumed;
	if (resumed)
	{
		const CodexTokens *before;

		G_LOCK(codex_totals);
		before = codex_totals != NULL ? g_hash_table_lookup(codex_totals, thread) : NULL;
		if (before != NULL)
		{
			base->before = *before;
			base->known = TRUE;
		}
		else if (self->usage_file != NULL && *self->usage_file != '\0')
		{
			base->known = codex_usage_file_lookup(self->usage_file, thread,
			                                      &base->before);
		}
		G_UNLOCK(codex_totals);
	}
	else
	{
		codex_totals_store(self, thread, &nothing);
	}
	g_object_set_data_full(G_OBJECT(response), "ai-codex-run-base", base,
	                       codex_run_base_free);
}

/*
 * @tokens, the total turn.completed reported, made this run's own.  A
 * total below the one kept is not a count to go on from -- what was kept is
 * wrong, or codex began again -- and how much of it is this run's is not
 * known.  It is never booked whole: exec names no usage but the total.
 *
 * Returns: %FALSE when it is not known what this run used
 */
static gboolean
codex_run_usage(AiCodexCliClient *self, AiResponse *response, CodexTokens *tokens)
{
	CodexRunBase *base = g_object_get_data(G_OBJECT(response), "ai-codex-run-base");

	if (base == NULL)
		return TRUE;
	codex_totals_store(self, base->thread, tokens);
	if (!base->known)
		return FALSE;
	if (tokens->input < base->before.input || tokens->output < base->before.output)
		return FALSE;
	tokens->input -= base->before.input;
	tokens->output -= base->before.output;
	tokens->cached = MAX(tokens->cached - base->before.cached, 0);
	tokens->cache_write = MAX(tokens->cache_write - base->before.cache_write, 0);
	return TRUE;
}

/*
 * What @obj, the event that ends an exec turn, says the turn used, onto
 * @response and into @events.  No usage at all, rather than a total that is
 * not the turn's, when the thread's earlier share is not known.
 */
static void
codex_exec_usage(AiCodexCliClient *self, JsonObject *obj, AiResponse *response,
                 GPtrArray *events)
{
	JsonObject *u = ai_json_get_object(obj, "usage");
	CodexTokens tokens = { 0, 0, 0, 0 };
	g_autoptr(AiUsage) usage = NULL;
	gint64 cost;

	if (u == NULL)
		return;
	tokens.input = usage_tokens(u, "input_tokens");
	tokens.cached = usage_tokens(u, "cached_input_tokens");
	tokens.cache_write = usage_tokens(u, "cache_write_input_tokens");
	tokens.output = usage_tokens(u, "output_tokens");
	if (!codex_run_usage(self, response, &tokens))
		return;

	cost = codex_cost_micros(ai_cli_client_get_model(AI_CLI_CLIENT(self)),
	                         tokens.input, tokens.cached, tokens.output, FALSE);
	usage = ai_usage_new(tokens.input, tokens.output);
	ai_usage_set_cache_tokens(usage,
		json_object_has_member(u, "cached_input_tokens") ? tokens.cached : -1,
		json_object_has_member(u, "cache_write_input_tokens")
			? tokens.cache_write : -1);

	ai_response_set_usage(response, usage);
	/* -1, not 0, when the model has no published rate: zero would
	 * paint the turn as free. A priced model also lands on the
	 * response so a non-streaming caller sees the same figure. */
	if (cost >= 0)
		ai_response_set_cost_micros(response, cost);
	g_ptr_array_add(events, ai_event_new_usage(usage, cost));
}

/* The most patch text one changed file contributes. */
#define CODEX_DIFF_MAX 65536

typedef struct
{
	gchar *dir;         /* owned; a git directory of our own, in /tmp */
	gchar *toplevel;    /* owned; the work tree, NULL without a baseline */
	gchar *objects;     /* owned */
	gchar *index;       /* owned */
} GitView;

/*
 * One short git command in the client's directory, its stdout read to
 * @max_bytes or @deadline, whichever comes first, and never unbounded.
 * Takes @argv's strings as they are; @git_dir, when set, replaces the
 * repository's own directory (see GitView).
 *
 * Returns: %FALSE when git could not run, failed (an exit status above
 *   @max_status) or said nothing.
 */
static gboolean
git_capture(
	AiCliClient         *client,
	const GitView       *view,
	const gchar * const *argv,
	gsize                max_bytes,
	gint                 max_status,
	gint64               deadline,
	gchar              **text,
	gboolean            *truncated
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GString) output = g_string_new(NULL);
	GInputStream *stream;
	const gchar *cwd = ai_cli_client_get_working_directory(client);
	gboolean eof = FALSE;

	*text = NULL;
	*truncated = FALSE;
	if (g_get_monotonic_time() >= deadline) return FALSE;
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                    G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	if (cwd != NULL) g_subprocess_launcher_set_cwd(launcher, cwd);
	g_subprocess_launcher_setenv(launcher, "GIT_OPTIONAL_LOCKS", "0", TRUE);
	/* An object that is missing stays missing: git would otherwise fetch it
	 * from the remote the repository names, with the programs it names. */
	g_subprocess_launcher_setenv(launcher, "GIT_NO_LAZY_FETCH", "1", TRUE);
	if (view != NULL)
	{
		static const gchar * const ours[] = {
			"GIT_COMMON_DIR", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT",
			"GIT_CONFIG", "GIT_ATTR_SOURCE", "GIT_WORK_TREE",
			"GIT_OBJECT_DIRECTORY", "GIT_INDEX_FILE", NULL
		};
		guint i;

		for (i = 0; ours[i] != NULL; i++)
			g_subprocess_launcher_unsetenv(launcher, ours[i]);
		g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
		g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL", "/dev/null", TRUE);
		g_subprocess_launcher_setenv(launcher, "GIT_DIR", view->dir, TRUE);
		if (view->toplevel != NULL)
		{
			g_subprocess_launcher_setenv(launcher, "GIT_WORK_TREE", view->toplevel, TRUE);
			g_subprocess_launcher_setenv(launcher, "GIT_OBJECT_DIRECTORY", view->objects, TRUE);
			g_subprocess_launcher_setenv(launcher, "GIT_INDEX_FILE", view->index, TRUE);
		}
	}
	process = g_subprocess_launcher_spawnv(launcher, argv, NULL);
	if (process == NULL) return FALSE;
	stream = g_subprocess_get_stdout_pipe(process);
	if (!G_IS_POLLABLE_INPUT_STREAM(stream) ||
	    !g_pollable_input_stream_can_poll(G_POLLABLE_INPUT_STREAM(stream)))
	{
		g_subprocess_force_exit(process);
		return FALSE;
	}

	/* Poll with a shared event deadline: eight changed files cannot cause
	 * eight independent long stalls. */
	while (output->len < max_bytes && g_get_monotonic_time() < deadline)
	{
		gchar buffer[4096];
		g_autoptr(GError) error = NULL;
		gssize size = g_pollable_input_stream_read_nonblocking(
			G_POLLABLE_INPUT_STREAM(stream), buffer,
			MIN(sizeof buffer, max_bytes - output->len), NULL, &error);
		if (size > 0) g_string_append_len(output, buffer, size);
		else if (size == 0) { eof = TRUE; break; }
		else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
			g_usleep(1000);
		else break;
	}
	if (!eof)
	{
		g_subprocess_force_exit(process);
		*truncated = TRUE;
	}
	else
	{
		gint remaining = (gint)MAX(1, (deadline - g_get_monotonic_time()) / 1000);
		if (!ai_subprocess_communicate_utf8_bounded(process, NULL, remaining,
		                                          NULL, NULL, NULL, NULL) ||
		    !g_subprocess_get_if_exited(process) ||
		    g_subprocess_get_exit_status(process) > max_status)
			return FALSE;
	}
	if (output->len == 0) return FALSE;
	*text = g_string_free(g_steal_pointer(&output), FALSE);
	return TRUE;
}

static void
git_view_free(GitView *view)
{
	static const gchar * const names[] = { "HEAD", "config", "refs", "objects", NULL };
	guint i;

	for (i = 0; view->dir != NULL && names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(view->dir, names[i], NULL);
		(void)g_remove(path);
	}
	if (view->dir != NULL)
		(void)g_rmdir(view->dir);
	g_free(view->dir);
	g_free(view->toplevel);
	g_free(view->objects);
	g_free(view->index);
	g_free(view);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GitView, git_view_free)

/*
 * The repository around the client's directory, seen without its
 * configuration.
 *
 * The working directory is the agent's to write, and what is in it may
 * claim to be a repository.  A repository's configuration names programs
 * git runs while diffing -- filters, a file system monitor, whatever git
 * grows next -- and this diff runs outside the agent's sandbox.  Switching
 * the known ones off by name is a list that has already been one short.  So
 * git is given a directory of our own, whose configuration says nothing,
 * and only the *data* of the repository: its objects, its index, its HEAD
 * and its work tree.  An attribute naming a filter then names nothing.
 *
 * `rev-parse` runs under the repository's own configuration, so it is asked
 * for names only and never made to open an object: opening one a partial
 * clone lacks is a fetch, and older gits ignore GIT_NO_LAZY_FETCH.  Hence
 * HEAD as it is, not peeled to its commit.  Without a repository or a
 * commit there is no baseline, and the view can still show a new file.
 */
static GitView *
git_view_new(AiCliClient *client, gint64 deadline)
{
	static const gchar * const ask[] = {
		"git", "--no-pager", "-c", "core.fsmonitor=false",
		"-c", "safe.bareRepository=explicit",
		"rev-parse", "--path-format=absolute", "--show-toplevel",
		"--git-path", "objects", "--git-path", "index",
		"--show-object-format", "HEAD", NULL
	};
	g_autoptr(GitView) view = g_new0(GitView, 1);
	g_autofree gchar *answer = NULL;
	g_autofree gchar *head_path = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *refs = NULL;
	g_autofree gchar *objects = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *head = NULL;
	const gchar *format = "sha1";
	g_auto(GStrv) lines = NULL;
	gboolean truncated;

	view->dir = g_dir_make_tmp("ai-glib-git-XXXXXX", NULL);
	if (view->dir == NULL) return NULL;

	if (git_capture(client, NULL, ask, 16384, 0, deadline, &answer, &truncated) &&
	    !truncated)
		lines = g_strsplit(answer, "\n", -1);

	/* Five lines and the end; a path with a newline in it has no preview. */
	if (lines != NULL && g_strv_length(lines) == 6 && *lines[5] == '\0' &&
	    (g_str_equal(lines[3], "sha1") || g_str_equal(lines[3], "sha256")) &&
	    strlen(lines[4]) >= 40 &&
	    strspn(lines[4], "0123456789abcdef") == strlen(lines[4]))
	{
		view->toplevel = g_strdup(lines[0]);
		view->objects = g_strdup(lines[1]);
		view->index = g_strdup(lines[2]);
		format = lines[3];
		head = g_strconcat(lines[4], "\n", NULL);
	}
	else head = g_strdup("ref: refs/heads/none\n");

	head_path = g_build_filename(view->dir, "HEAD", NULL);
	config_path = g_build_filename(view->dir, "config", NULL);
	refs = g_build_filename(view->dir, "refs", NULL);
	objects = g_build_filename(view->dir, "objects", NULL);
	config = g_strdup_printf("[core]\n\trepositoryformatversion = 1\n\tbare = false\n"
	                         "[extensions]\n\tobjectformat = %s\n", format);
	if (!g_file_set_contents(head_path, head, -1, NULL) ||
	    !g_file_set_contents(config_path, config, -1, NULL) ||
	    g_mkdir(refs, 0700) != 0 || g_mkdir(objects, 0700) != 0)
		return NULL;
	return g_steal_pointer(&view);
}

/*
 * Capture a bounded diff once, at event receipt.  Never runs a program the
 * working directory names (GitView), nor a shell.  A submodule is another
 * repository with a configuration of its own, so none is looked into.
 */
static gboolean
capture_diff(
	AiCliClient   *client,
	const GitView *view,
	const gchar   *path,
	gboolean       added,
	gint64         deadline,
	gchar        **patch,
	gboolean      *truncated
){
	const gchar *argv[] = {
		"git", "--no-pager", "--literal-pathspecs", "-c", "core.fsmonitor=false",
		"diff", "--no-ext-diff", "--no-textconv", "--ignore-submodules=all",
		"--no-color", "--no-renames", "--unified=3",
		added ? "--no-index" : "HEAD", "--", added ? "/dev/null" : path,
		added ? path : NULL, NULL
	};

	*patch = NULL;
	*truncated = FALSE;
	if (!added && view->toplevel == NULL) return FALSE;
	return git_capture(client, view, argv, CODEX_DIFF_MAX, added ? 1 : 0,
	                   deadline, patch, truncated);
}

/* Codex exec reports paths and kinds, not edit hunks. Supplement successful
 * events with explicitly labeled working-tree context, never pretend it is
 * the exact patch. Provider-supplied diffs always take precedence. */
static void
capture_file_changes(AiCliClient *client, JsonObject *item)
{
	JsonArray *changes = ai_json_get_array(item, "changes");
	gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
	g_autoptr(GitView) view = NULL;
	guint i;

	if (changes == NULL ||
	    g_strcmp0(ai_json_get_string(item, "status", NULL), "completed") != 0)
		return;
	for (i = 0; i < json_array_get_length(changes) && i < 8; i++)
	{
		JsonObject *change = ai_json_array_get_object(changes, i);
		const gchar *path = ai_json_get_string(change, "path", NULL);
		g_autofree gchar *patch = NULL;
		gboolean truncated = FALSE;
		gboolean added = FALSE;

		if (path == NULL || *path == '\0' ||
		    ai_json_get_string(change, "diff", NULL) != NULL) continue;
		if (view == NULL && (view = git_view_new(client, deadline)) == NULL)
			return;
		if (!capture_diff(client, view, path, FALSE, deadline, &patch, &truncated))
		{
			if (g_strcmp0(ai_json_get_string(change, "kind", NULL), "add") != 0 ||
			    !capture_diff(client, view, path, TRUE, deadline, &patch, &truncated)) continue;
			added = TRUE;
		}
		json_object_set_string_member(change, "diff", patch);
		json_object_set_string_member(change, "diff_source",
		                              added ? "current_file" : "working_tree");
		json_object_set_boolean_member(change, "diff_truncated", truncated);
	}
}

/*
 * What codex said went wrong, readable. Codex passes a failed API call's
 * whole response body through as the message -- {"type":"error",
 * "status":400,"error":{"message":"The 'gpt-5.5' model is not supported
 * when using Codex with a ChatGPT account.",...}} -- so the sentence a
 * person needs is two levels down. ai_http_error_extract_message() reads
 * that envelope for the HTTP providers already, and gives plain text back
 * bounded and unchanged.
 */
static gchar *
codex_error_text(const gchar *raw)
{
    if (raw == NULL || *raw == '\0')
        return NULL;
    return ai_http_error_extract_message(raw, strlen(raw));
}

static gboolean
parse_events(AiCliClient *client, const gchar *line, AiResponse *response,
             GPtrArray *events, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonObject *obj, *item;
    const gchar *type, *kind;
    while (line != NULL && g_ascii_isspace(*line)) line++;
    if (line == NULL || !*line) return TRUE;
    if (codex_uses_app_server(AI_CODEX_CLI_CLIENT(client)))
        return parse_app_server_line(AI_CODEX_CLI_CLIENT(client), line, response,
                                     events, error);
    if (!json_parser_load_from_data(parser, line, -1, NULL)) goto malformed;
    obj = ai_json_root_object(parser);
    type = ai_json_get_string(obj, "type", NULL);
    if (type == NULL) goto malformed;
    if (g_str_equal(type, "thread.started"))
    {
        const gchar *id = ai_json_get_string(obj, "thread_id", NULL);
        const gchar *session = ai_cli_client_get_session_id(client);
        gboolean resumed;

        if (id == NULL || !*id) goto malformed;
        /* As build_argv() decides `resume`: by id, or --last with none. */
        resumed = session != NULL && *session != '\0'
            ? g_str_equal(session, id)
            : AI_CODEX_CLI_CLIENT(client)->continue_session;
        codex_run_begin(AI_CODEX_CLI_CLIENT(client), response, id, resumed);
        if (ai_cli_client_get_session_persistence(client))
            ai_cli_client_set_session_id(client, id);
    }
    else if (g_str_equal(type, "turn.started"))
    {
        ai_response_set_stop_reason(response, AI_STOP_REASON_NONE);
        g_ptr_array_add(events, ai_event_new(AI_EVENT_STREAM_START));
    }
    else if (g_str_equal(type, "error"))
    {
        /*
         * Not the end of the turn. Codex writes this for a retry notice as
         * well as for the fault that will end it, and a fatal one is always
         * followed by turn.failed -- which is where the turn ends. Stopping
         * here also read the *first* such line as the answer. The message
         * is kept so that output ending with no turn.failed at all still
         * reports what codex said rather than a parse error.
         */
        AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
        g_autofree gchar *text = codex_error_text(ai_json_get_string(obj, "message", NULL));

        if (text != NULL)
        {
            g_ptr_array_add(events, ai_event_new_status(text));
            g_free(self->last_error);
            self->last_error = g_steal_pointer(&text);
        }
    }
    else if (g_str_equal(type, "turn.failed"))
    {
        g_autofree gchar *text = codex_error_text(
            ai_json_get_string(ai_json_get_object(obj, "error"), "message",
                               ai_json_get_string(obj, "message", NULL)));

        /* Codex reports none here today; the turn's own if it does. */
        codex_exec_usage(AI_CODEX_CLI_CLIENT(client), obj, response, events);
        g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION, "%s",
                    text != NULL ? text : "Codex turn failed");
        return FALSE;
    }
    else if (g_str_equal(type, "turn.completed"))
    {
        codex_exec_usage(AI_CODEX_CLI_CLIENT(client), obj, response, events);
        ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
    }
    else if (g_str_has_prefix(type, "item."))
    {
        gboolean completed = g_str_equal(type, "item.completed");
        item = ai_json_get_object(obj, "item");
        kind = ai_json_get_string(item, "type", NULL);
        if (kind == NULL) goto malformed;
        if (g_str_equal(kind, "agent_message") || g_str_equal(kind, "reasoning"))
        {
            const gchar *text = ai_json_get_string(item, "text", NULL);
            if (!completed) return TRUE; /* updates are cumulative snapshots */
            if (text == NULL) goto malformed;
            if (g_str_equal(kind, "reasoning"))
                g_ptr_array_add(events, ai_event_new_thinking_delta(text));
            else
            {
                g_autoptr(AiTextContent) block = ai_text_content_new(text);
                ai_response_add_content_block(response, AI_CONTENT_BLOCK(g_steal_pointer(&block)));
                g_ptr_array_add(events, ai_event_new_text_delta(text));
            }
        }
        else if (g_str_equal(kind, "command_execution") || g_str_equal(kind, "file_change") ||
                 g_str_equal(kind, "mcp_tool_call") || g_str_equal(kind, "web_search") ||
                 g_str_equal(kind, "tool_call"))
        {
            const gchar *id = ai_json_get_string(item, "id", NULL);
            /* "tool_call" is every tool without a kind of its own; it names it. */
            const gchar *name = g_str_equal(kind, "tool_call")
                ? ai_json_get_string(item, "tool", kind) : kind;
            g_autoptr(AiToolUse) tool = NULL;
            if (id == NULL) goto malformed;
            if (completed && g_str_equal(kind, "file_change"))
                capture_file_changes(client, item);
            tool = ai_tool_use_new(id, name, ai_json_get_node(obj, "item"));
            if (g_str_equal(type, "item.started"))
                g_ptr_array_add(events, ai_event_new_tool_started(tool));
            if (completed)
            {
                g_autofree gchar *serialized = json_to_string(ai_json_get_node(obj, "item"), FALSE);
                const gchar *output = ai_json_get_string(item, "aggregated_output", serialized);
                gboolean failed = g_strcmp0(ai_json_get_string(item, "status", ""), "failed") == 0 ||
                                  ai_json_get_int(item, "exit_code", 0) != 0 ||
                                  ai_json_get_node(item, "error") != NULL;
                g_autoptr(AiToolResult) result = ai_tool_result_new_with_name(id, name, output, failed);
                g_ptr_array_add(events, ai_event_new_tool_finished(tool, result));
            }
        }
        else if (g_str_equal(kind, "error"))
        {
            /*
             * An error *item* is codex's non-fatal notice -- "Model
             * metadata for `x` not found. Defaulting to fallback metadata"
             * is one, written before the turn even starts. Failing on it
             * reported that warning as the reason every turn on an
             * unlisted model failed, while the real refusal (a ChatGPT
             * login cannot use the model) arrived two lines later and was
             * never read. It is a status, and deliberately not kept as
             * last_error: naming a warning as the cause is the bug.
             */
            const gchar *text = ai_json_get_string(item, "message", NULL);

            if (completed && text != NULL && *text != '\0')
                g_ptr_array_add(events, ai_event_new_status(text));
        }
        /*
         * Unknown item kinds are dropped. Relaying the raw JSON as
         * STATUS would paint process chatter into the transcript the
         * way claude-code's thinking_tokens heartbeats did; a kind we
         * do not recognise is not something worth telling a human.
         */
    }
    return TRUE;
malformed:
    g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR, "Malformed Codex JSONL event");
    return FALSE;
}

static gboolean
parse_line(AiCliClient *client, const gchar *line, AiResponse *response,
           gchar **delta, GError **error)
{
    g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);
    *delta = NULL;
    if (!parse_events(client, line, response, events, error)) return FALSE;
    *delta = ai_cli_client_events_to_delta(events);
    return TRUE;
}

/*
 * A turn that stopped before turn.completed: say what codex last reported
 * as an error when it reported one, since that is why, and fall back to
 * the parse error only when it said nothing.
 */
static void
set_unfinished_error(AiCodexCliClient *self, AiResponse *response, GError **error)
{
    /* The response is dropped for the error; what it used is not. */
    ai_cli_client_note_failed_usage(AI_CLI_CLIENT(self), response);
    if (self->last_error != NULL)
        g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION, "%s", self->last_error);
    else
        g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                            "Codex output ended before turn.completed");
}

static AiResponse *
parse_output(AiCliClient *client, const gchar *json, GError **error)
{
    g_autoptr(AiResponse) response = ai_response_new("", ai_cli_client_get_model(client));
    g_auto(GStrv) lines = g_strsplit(json != NULL ? json : "", "\n", -1);
    guint i;
    g_clear_pointer(&AI_CODEX_CLI_CLIENT(client)->last_error, g_free);
    for (i = 0; lines[i] != NULL; i++)
    {
        g_autoptr(GPtrArray) events = g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);
        if (!parse_events(client, lines[i], response, events, error))
        {
            ai_cli_client_note_failed_usage(client, response);
            return NULL;
        }
    }
    if (ai_response_get_stop_reason(response) != AI_STOP_REASON_END_TURN)
    {
        set_unfinished_error(AI_CODEX_CLI_CLIENT(client), response, error);
        return NULL;
    }
    return g_steal_pointer(&response);
}

static void
finalize(GObject *object)
{
    AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(object);
    GList *l;

    /*
     * Image files outlive a cancelled turn until here.  A worker unlinks
     * each real path; finalize does not wait (VENTURE #322).
     * clear_image_files() would unlink on this thread.  A placeholder
     * left by a launch that never wrote the file is not a path.
     */
    for (l = self->image_files; l != NULL; l = l->next)
    {
        const gchar *path = l->data;

        if (path != NULL && !ai_cli_client_is_spill_word(path))
            ai_cli_unlink_in_background(path);
    }
    g_clear_list(&self->image_files, g_free);
    g_free(self->sandbox);
    g_free(self->additional_directories);
    g_free(self->profile);
    g_free(self->turn_system_prompt);
    g_strfreev(self->mcp_overrides);
    g_free(self->last_error);
    g_free(self->transport);
    g_free(self->usage_file);
    g_clear_pointer(&self->pending_rpc, codex_rpc_free);
    ai_cli_tools_off_clear(&self->tools_off);
    G_OBJECT_CLASS(ai_codex_cli_client_parent_class)->finalize(object);
}

/*
 * One Codex MCP grant read (VENTURE #413).  The worker reads and checks
 * the host's file and builds the -c overrides; the client is updated
 * only from the caller, in codex_endpoint_commit().
 */
typedef struct
{
	gchar  *path;
	gchar **overrides;
} CodexEndpointJob;

static void
codex_endpoint_job_free(gpointer data)
{
	CodexEndpointJob *job = data;

	g_free(job->path);
	g_strfreev(job->overrides);
	g_free(job);
}

/*
 * Accept only the small JSON/TOML intersection needed for stdio MCP
 * servers. This prevents a host fragment from changing sandbox or model
 * configuration, and rejects malformed values before launching Codex.
 * Pure: no I/O and no client state, so it runs on the worker.
 *
 * Returns: (transfer full) (nullable): the NULL-terminated overrides, or
 *   %NULL with @error set
 */
static gchar **
codex_endpoint_parse(gchar *contents, gsize length, GError **error)
{
	g_auto(GStrv) lines = NULL;
	g_autoptr(GPtrArray) overrides = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GHashTableIter iter;
	gpointer stored_key;
	guint i;

	if (length > 65536 || strlen(contents) != length || !g_utf8_validate(contents, length, NULL))
		goto invalid;
	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_auto(GStrv) path = NULL;
		gchar *line = g_strstrip(lines[i]);
		gchar *equals;
		gchar *key;
		gchar *value;
		JsonNode *node;
		guint j;

		if (*line == '\0' || *line == '#') continue;
		equals = strchr(line, '=');
		if (equals == NULL) goto invalid;
		*equals = '\0';
		key = g_strstrip(line);
		value = g_strstrip(equals + 1);
		path = g_strsplit(key, ".", -1);
		if (g_strv_length(path) != 3 || !g_str_equal(path[0], "mcp_servers") || !*path[1])
			goto invalid;
		for (j = 0; path[1][j] != '\0'; j++)
			if (!g_ascii_isalnum(path[1][j]) && path[1][j] != '_' && path[1][j] != '-')
				goto invalid;
		if (!g_hash_table_add(keys, g_strdup(key))) goto invalid;
		if (!json_parser_load_from_data(parser, value, -1, NULL)) goto invalid;
		node = json_parser_get_root(parser);
		if (g_str_equal(path[2], "command"))
		{
			if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING ||
			    !*json_node_get_string(node)) goto invalid;
		}
		else if (g_str_equal(path[2], "args"))
		{
			JsonArray *array;
			if (!JSON_NODE_HOLDS_ARRAY(node)) goto invalid;
			array = json_node_get_array(node);
			for (j = 0; j < json_array_get_length(array); j++)
			{
				JsonNode *element = json_array_get_element(array, j);
				if (!JSON_NODE_HOLDS_VALUE(element) || json_node_get_value_type(element) != G_TYPE_STRING)
					goto invalid;
			}
		}
		else if (g_str_equal(path[2], "required"))
		{
			if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_BOOLEAN)
				goto invalid;
		}
		else if (g_str_equal(path[2], "default_tools_approval_mode"))
		{
			/* Host fragments may authorize their own tools, never global policy. */
			if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING ||
			    g_strcmp0(json_node_get_string(node), "approve") != 0)
				goto invalid;
		}
		else goto invalid;
		/* JSON permits \\/, while TOML does not; reject that ambiguous escape. */
		if (strstr(value, "\\/") != NULL) goto invalid;
		g_ptr_array_add(overrides, g_strdup_printf("%s=%s", key, value));
	}
	if (overrides->len == 0) goto invalid;
	/* Every server needs its own command; args or required alone must not
	 * inherit an unrelated user command. */
	g_hash_table_iter_init(&iter, keys);
	while (g_hash_table_iter_next(&iter, &stored_key, NULL))
	{
		const gchar *key = (const gchar *)stored_key;
		if (!g_str_has_suffix(key, ".command"))
		{
			g_autofree gchar *prefix = g_strndup(key, strrchr(key, '.') - key);
			g_autofree gchar *command_key = g_strconcat(prefix, ".command", NULL);
			if (!g_hash_table_contains(keys, command_key)) goto invalid;
		}
	}
	g_ptr_array_add(overrides, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&overrides), FALSE);

invalid:
	g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		"Invalid Codex MCP configuration: expected unique mcp_servers.NAME.command/args/required/default_tools_approval_mode JSON assignments (maximum 64 KiB)");
	return NULL;
}

/*
 * Worker: read the grant file once, bounded, and parse it.  The snapshot
 * taken here is what the client keeps, so deleting or replacing the
 * host's file cannot change a grant after it has been applied.
 */
static void
codex_endpoint_worker(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	CodexEndpointJob *job = task_data;
	g_autofree gchar *contents = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInputStream) input = NULL;
	GError *error = NULL;
	gsize length;

	(void)source_object;

	ai_cli_client_invoke_fs_hook(cancellable);
	if (g_cancellable_set_error_if_cancelled(cancellable, &error))
	{
		g_task_return_error(task, error);
		return;
	}

	file = g_file_new_for_path(job->path);
	input = g_file_read(file, cancellable, &error);
	if (input == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	contents = g_malloc0(65538);
	if (!g_input_stream_read_all(G_INPUT_STREAM(input), contents, 65537, &length,
	                             cancellable, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	job->overrides = codex_endpoint_parse(contents, length, &error);
	if (job->overrides == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/* Caller: the only place the client's grant is replaced. */
static void
codex_endpoint_commit(AiCodexCliClient *self, CodexEndpointJob *job)
{
	g_strfreev(self->mcp_overrides);
	self->mcp_overrides = g_steal_pointer(&job->overrides);
}

static CodexEndpointJob *
codex_endpoint_job_new(const gchar *path, GError **error)
{
	CodexEndpointJob *job;

	if (path == NULL || *path == '\0')
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			"Invalid Codex MCP configuration: expected unique mcp_servers.NAME.command/args/required/default_tools_approval_mode JSON assignments (maximum 64 KiB)");
		return NULL;
	}
	job = g_new0(CodexEndpointJob, 1);
	job->path = g_strdup(path);
	return job;
}

/*
 * endpoint_applied:
 * @client: the receiving CLI client
 * @endpoint: (nullable): the granted configuration file
 * @error: return location for a configuration error
 *
 * Delivers an %AI_ENDPOINT_KIND_MCP_CONFIG_CODEX grant as -c overrides.
 * The file is read and checked on a worker (codex_endpoint_worker()) and
 * kept as a snapshot.  This joins the worker, so apply is finished when
 * it returns; a loop that must keep dispatching uses
 * ai_codex_cli_client_prepare_endpoint_async().  Revocation clears it.
 *
 * Returns: whether the grant was accepted
 */
static gboolean
endpoint_applied(
	AiCliClient           *client,
	const AiAgentEndpoint *endpoint,
	GError               **error
){
	AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
	CodexEndpointJob *job;
	GTask *task;
	gboolean ok;

	/* Failed replacement must not leave a revoked grant active. */
	g_clear_pointer(&self->mcp_overrides, g_strfreev);
	if (endpoint == NULL || g_strcmp0(endpoint->kind, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX) != 0)
		return TRUE;
	job = codex_endpoint_job_new(endpoint->value, error);
	if (job == NULL)
		return FALSE;

	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, job, codex_endpoint_job_free);
	g_task_run_in_thread_sync(task, codex_endpoint_worker);
	ok = g_task_propagate_boolean(task, error);
	if (ok)
		codex_endpoint_commit(self, job);
	g_object_unref(task);
	return ok;
}

void
ai_codex_cli_client_prepare_endpoint_async(
	AiCliClient         *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GError) error = NULL;
	CodexEndpointJob *job;
	GTask *task;

	g_return_if_fail(AI_IS_CODEX_CLI_CLIENT(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_codex_cli_client_prepare_endpoint_async);
	g_task_set_check_cancellable(task, FALSE);
	job = codex_endpoint_job_new(path, &error);
	if (job == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	g_task_set_task_data(task, job, codex_endpoint_job_free);
	g_task_run_in_thread(task, codex_endpoint_worker);
	g_object_unref(task);
}

gboolean
ai_codex_cli_client_prepare_endpoint_finish(
	AiCliClient   *self,
	GAsyncResult  *result,
	GError       **error
){
	CodexEndpointJob *job;

	g_return_val_if_fail(AI_IS_CODEX_CLI_CLIENT(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	job = g_task_get_task_data(G_TASK(result));
	if (!g_task_propagate_boolean(G_TASK(result), error))
	{
		g_clear_pointer(&AI_CODEX_CLI_CLIENT(self)->mcp_overrides, g_strfreev);
		return FALSE;
	}
	codex_endpoint_commit(AI_CODEX_CLI_CLIENT(self), job);
	return TRUE;
}

/* ai_tool_endpoint_consumer_apply_async()'s hook: only a granted file
 * has I/O to do; a revoke or the environment kind is applied inline. */
static gboolean
codex_endpoint_prepare(
	AiCliClient           *self,
	const AiAgentEndpoint *endpoint,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	if (endpoint == NULL || endpoint->value == NULL ||
	    g_strcmp0(endpoint->kind, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX) != 0)
		return FALSE;
	ai_codex_cli_client_prepare_endpoint_async(self, endpoint->value,
	                                           cancellable, callback, user_data);
	return TRUE;
}

static const gchar * const endpoint_kinds[] = {
	AI_ENDPOINT_KIND_ENV,
	AI_ENDPOINT_KIND_MCP_CONFIG_CODEX,
	NULL
};

/*
 * What codex prints when it is limited, throttled or signed out, and what
 * each means.  Read out of codex-cli 0.163.0-alpha.10.2 (the binary's
 * strings; the Display impls of CodexErr in codex-rs core/src/error.rs and
 * the login/token-refresh messages in codex-rs login), and reaching us as
 * the message of a turn.failed or error event, or on stderr:
 *
 *   "You've hit your usage limit. ... Try again at 3:45 PM."
 *   "You've hit your usage limit. ... Try again at Sep 5th, 2025 3:45 PM."
 *   "You've hit your usage limit for <model>. Switch to another model now,
 *    or try again at ..."                  (UsageLimitReachedError)
 *   "Quota exceeded. Check your plan and billing details."  (QuotaExceeded)
 *   "To use Codex with your ChatGPT plan, upgrade to Plus: ..."
 *                                           (UsageNotIncluded)
 *   "exceeded retry limit, last status: 429 Too Many Requests, request id: ..."
 *                                           (RetryLimit)
 *   "Your access token could not be refreshed because your refresh token
 *    has expired. Please log out and sign in again."  (RefreshTokenFailed)
 *   "no Codex credentials were found" / "Run codex login or provide an API
 *    key through a supported auth env var."  / "Not logged in"
 *
 * The usage-limit text's reset ("Try again at 3:45 PM", local time, or a
 * dated "Sep 5th, 2025 3:45 PM") is read by ai_session_limit_parse_reset().
 * The snake_case codes are the API's error types, which codex passes
 * through when it forwards a response body whole.
 */
static const AiCliLimitPattern codex_limit_patterns[] = {
    { AI_ERROR_SESSION_LIMIT, "hit your usage limit" },
    { AI_ERROR_SESSION_LIMIT, "usage_limit_reached" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "quota exceeded" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "insufficient_quota" },
    { AI_ERROR_INSUFFICIENT_QUOTA, "to use codex with your chatgpt plan" },
    { AI_ERROR_RATE_LIMITED, "too many requests" },
    { AI_ERROR_RATE_LIMITED, "rate limit" },
    { AI_ERROR_RATE_LIMITED, "rate_limit_exceeded" },
    { AI_ERROR_INVALID_API_KEY, "sign in again" },
    { AI_ERROR_INVALID_API_KEY, "access token could not be refreshed" },
    { AI_ERROR_INVALID_API_KEY, "no codex credentials were found" },
    { AI_ERROR_INVALID_API_KEY, "codex login" },
    { AI_ERROR_INVALID_API_KEY, "not logged in" },
    { AI_ERROR_INVALID_API_KEY, "401 unauthorized" },
    { AI_ERROR_INVALID_API_KEY, "invalid_api_key" },
    { AI_ERROR_INVALID_API_KEY, "incorrect api key" },
    { 0, NULL }
};

/*
 * codex keeps auth.json, config.toml and its sessions under CODEX_HOME.
 */
static const gchar * const codex_config_dir_env[] = { "CODEX_HOME", NULL };

/* ================================================================
 * The app-server transport
 *
 * `codex app-server` speaks JSON-RPC over stdio: one JSON object per
 * line each way, without the "jsonrpc":"2.0" member (codex-rs
 * app-server-protocol/src/rpc.rs).  Everything below was written from
 * the published protocol of openai/codex rust-v0.169.0 (commit
 * d32063f96c2dff1dc96af839b3952abb6acfeda4): the JSON schemas in
 * codex-rs/app-server-protocol/schema/json, the v2 types in
 * app-server-protocol/src/protocol/v2, and turn/steer's handler in
 * app-server/src/request_processors/turn_processor.rs.  It has been run
 * against tests/test-codex-app-server.c's fake server only, never a
 * real codex; docs/steering.org says how to check it against one.
 *
 * One process per turn, as with exec:
 *
 *   -> initialize {clientInfo}                       id 1
 *   <- result
 *   -> initialized                                   (notification)
 *   -> thread/start {model, cwd, sandbox, approvalPolicy, ephemeral}
 *      or thread/resume {threadId, ...}              id 2
 *   <- result {thread: {id}}
 *   -> turn/start {threadId, input, effort}          id 3
 *   <- result {turn: {id}}, then turn/started, item/started, item/completed, ...
 *   <- turn/completed {turn: {status, error}}
 *   -> EOF on stdin; app-server shuts down
 *
 * and while the turn runs, a steer is
 *
 *   -> turn/steer {threadId, expectedTurnId, input}  id 4, 5, ...
 *   <- result {turnId}             DELIVERED
 *   <- error  (no active turn, expected turn mismatch, not steerable)
 *                                  REFUSED
 *   (no answer within steer-timeout-ms)
 *                                  INDETERMINATE
 *
 * The process's stdin is the run's AiCliSteerChannel, so the handshake
 * lines the parser writes and the steers a caller writes share one
 * ordered pipe, and the channel's tri-state bookkeeping applies to
 * turn/steer exactly as it does to claude-code's echoed user events.
 * ================================================================ */

/* Request ids of the handshake; steers count on from CODEX_RPC_FIRST_STEER. */
#define CODEX_RPC_WARM         (0)   /* thread/loaded/list, to a kept process */
#define CODEX_RPC_INITIALIZE   (1)
#define CODEX_RPC_THREAD       (2)
#define CODEX_RPC_TURN         (3)
#define CODEX_RPC_FIRST_STEER  (4)

/* JSON-RPC error codes app-server uses (app-server/src/error_code.rs). */
#define CODEX_RPC_INTERNAL_ERROR (-32603)

/* Items remembered at once, and questions one request may ask. */
#define CODEX_ITEMS_MAX     (512)
#define CODEX_QUESTIONS_MAX (16)

/*
 * CodexRpc:
 *
 * One app-server run.  Built by build_stdin() from the client's settings
 * at the moment the run starts (kept in pending_rpc), then owned by the
 * run's steer channel from the first line codex writes, so it lives
 * exactly as long as the run and two runs never share one.
 */
typedef struct
{
	gint64      next_id;
	gchar      *thread_method;     /* "thread/start" or "thread/resume" */
	JsonNode   *thread_params;     /* complete */
	JsonNode   *turn_params;       /* threadId is added when known */
	gboolean    persist;           /* record the thread id as session id */
	gboolean    skip_permissions;  /* how approval requests are answered */

	gchar      *thread_id;         /* codex's, from thread/start|resume */
	gchar      *turn_id;           /* codex's, from turn/start or turn/started */
	gboolean    stream_started;
	gboolean    turn_done;

	GHashTable *streamed_items;    /* item ids that already sent deltas */
	gint64      input_tokens;
	gint64      cost_micros;       /* summed per response; see codex_cost_micros() */
	gboolean    cost_unknown;      /* a response could not be priced */
	gint64      output_tokens;
	gint64      context_tokens;	/* the last response's, cached included */
	gint64      context_window;
	gboolean    have_usage;

	gboolean    asks;              /* put requests to a person */
	GHashTable *items;             /* item id -> JsonNode, while it runs */
} CodexRpc;

static void
codex_node_free(gpointer data)
{
	json_node_unref(data);
}

static void
codex_rpc_free(gpointer data)
{
	CodexRpc *rpc = data;

	if (rpc == NULL) return;
	g_free(rpc->thread_method);
	g_clear_pointer(&rpc->thread_params, json_node_unref);
	g_clear_pointer(&rpc->turn_params, json_node_unref);
	g_free(rpc->thread_id);
	g_free(rpc->turn_id);
	g_clear_pointer(&rpc->streamed_items, g_hash_table_unref);
	g_clear_pointer(&rpc->items, g_hash_table_unref);
	g_free(rpc);
}

/*
 * codex_rpc_resolve_image:
 * @rpc: (type CodexRpc): a planned app-server run
 * @word: a placeholder from ai_cli_client_spill()
 * @path: the file it stands for
 *
 * Puts @path where turn/start's localImage input names @word: the turn
 * is planned in build_stdin, before an asynchronous launch's worker has
 * written its images (VENTURE #291).
 */
static void
codex_rpc_resolve_image(gpointer rpc, const gchar *word, const gchar *path)
{
	CodexRpc *plan = rpc;
	JsonObject *turn;
	JsonArray *input;
	guint i;

	if (plan->turn_params == NULL || !JSON_NODE_HOLDS_OBJECT(plan->turn_params))
		return;
	turn = json_node_get_object(plan->turn_params);
	if (!json_object_has_member(turn, "input"))
		return;
	input = json_object_get_array_member(turn, "input");
	for (i = 0; input != NULL && i < json_array_get_length(input); i++)
	{
		JsonObject *item = json_array_get_object_element(input, i);

		if (item != NULL &&
		    g_strcmp0(json_object_get_string_member_with_default(item, "path", NULL),
		              word) == 0)
			json_object_set_string_member(item, "path", path);
	}
}

/* Serializes a builder's root and terminates the line. */
static gchar *
codex_rpc_finish_line(JsonBuilder *builder)
{
	g_autoptr(JsonNode) root = json_builder_get_root(builder);
	g_autofree gchar *json = json_to_string(root, FALSE);

	return g_strconcat(json, "\n", NULL);
}

/*
 * codex_rpc_request_line:
 * @id: the request id, or -1 for a notification
 * @method: the method name
 * @params: (nullable) (transfer none): the params object
 *
 * Returns: (transfer full): one newline-terminated JSON-RPC line
 */
static gchar *
codex_rpc_request_line(gint64 id, const gchar *method, JsonNode *params)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	if (id >= 0)
	{
		json_builder_set_member_name(builder, "id");
		json_builder_add_int_value(builder, id);
	}
	json_builder_set_member_name(builder, "method");
	json_builder_add_string_value(builder, method);
	if (params != NULL)
	{
		json_builder_set_member_name(builder, "params");
		json_builder_add_value(builder, json_node_copy(params));
	}
	json_builder_end_object(builder);
	return codex_rpc_finish_line(builder);
}

/*
 * codex_rpc_result_line:
 * @id: (transfer none): the request id as codex sent it (number or string)
 * @result: (transfer full): the result object
 *
 * Returns: (transfer full): the response line
 */
static gchar *
codex_rpc_result_line(JsonNode *id, JsonNode *result)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_value(builder, json_node_copy(id));
	json_builder_set_member_name(builder, "result");
	json_builder_add_value(builder, result);
	json_builder_end_object(builder);
	return codex_rpc_finish_line(builder);
}

/* An error response for a request ai-glib does not serve. */
static gchar *
codex_rpc_error_line(JsonNode *id, gint64 code, const gchar *message)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_value(builder, json_node_copy(id));
	json_builder_set_member_name(builder, "error");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "code");
	json_builder_add_int_value(builder, code);
	json_builder_set_member_name(builder, "message");
	json_builder_add_string_value(builder, message);
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	return codex_rpc_finish_line(builder);
}

/* {"decision": <decision>} -- the shape of every approval answer. */
static JsonNode *
codex_rpc_decision(const gchar *decision)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "decision");
	json_builder_add_string_value(builder, decision);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/* [{"type":"text","text":@text}] plus one localImage per image file. */
static void
codex_rpc_add_input(JsonBuilder *builder, const gchar *text, GList *images)
{
	GList *l;

	json_builder_set_member_name(builder, "input");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, "text");
	json_builder_set_member_name(builder, "text");
	json_builder_add_string_value(builder, text);
	json_builder_end_object(builder);
	for (l = images; l != NULL; l = l->next)
	{
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "type");
		json_builder_add_string_value(builder, "localImage");
		json_builder_set_member_name(builder, "path");
		json_builder_add_string_value(builder, l->data);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
}

/*
 * codex_writable_root:
 * @self: a Codex client
 * @dir: one entry of additional-directories, stripped
 *
 * The directory as an absolute path for sandbox_workspace_write.
 * writable_roots, which takes absolute paths.  A relative entry is taken
 * relative to the working directory, as exec's --add-dir would.  Paths
 * that would need TOML escaping are refused rather than escaped: they go
 * into a -c override, and a quote there would end the string.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when unusable
 */
static gchar *
codex_writable_root(AiCodexCliClient *self, const gchar *dir)
{
	const gchar *cwd = ai_cli_client_get_working_directory(AI_CLI_CLIENT(self));
	const gchar *p;
	g_autofree gchar *base = NULL;

	for (p = dir; *p != '\0'; p++)
		if (*p == '"' || *p == '\\' || g_ascii_iscntrl(*p))
			return NULL;
	if (g_path_is_absolute(dir))
		return g_strdup(dir);
	/*
	 * One getcwd, and only when the client has no working directory.
	 * Left on this thread (VENTURE #322): it is not the file walk the
	 * ticket moved, and build_argv already runs on the caller.
	 */
	base = cwd != NULL ? g_strdup(cwd) : g_get_current_dir();
	return g_build_filename(base, dir, NULL);
}

/*
 * build_app_server_argv:
 * @self: a Codex client (policy already checked)
 * @system_prompt: (nullable): the turn's system prompt
 *
 * `codex [-c ...] app-server`.  Configuration that app-server has no
 * request field for goes in root -c overrides, which codex hands to the
 * app-server it starts (codex-rs/cli/src/main.rs): the granted MCP
 * servers, live web search (`web_search="live"`, what --search sets),
 * and the extra writable roots exec takes as --add-dir.  Everything
 * per-thread or per-turn -- model, sandbox, approval policy, working
 * directory, effort -- travels in thread/start and turn/start instead.
 *
 * `--profile` is refused: codex rejects it for app-server ("--profile
 * only applies to runtime commands", cli/src/main.rs), so passing it
 * would fail every turn after launch instead of before.
 *
 * Returns: (transfer full) (nullable): argv, or %NULL to fail closed
 */
static gchar **
build_app_server_argv(AiCodexCliClient *self, const gchar *system_prompt)
{
	g_autoptr(GPtrArray) args = g_ptr_array_new_with_free_func(g_free);
	const gchar *effort = ai_cli_client_get_effort_level(AI_CLI_CLIENT(self));

	if (self->profile != NULL && *self->profile != '\0')
		return NULL;
	if (!codex_effort_valid(effort))
		return NULL;

	g_free(self->turn_system_prompt);
	self->turn_system_prompt = g_strdup(system_prompt);

	arg(args, "codex");
	if (!append_exclusive_mcp_args(self, args))
		return NULL;
	if (self->mcp_overrides != NULL)
	{
		guint i;

		for (i = 0; self->mcp_overrides[i] != NULL; i++)
		{
			arg(args, "-c");
			arg(args, self->mcp_overrides[i]);
		}
	}
	if (self->search)
	{
		arg(args, "-c");
		arg(args, "web_search=\"live\"");
	}
	if (self->additional_directories != NULL)
	{
		g_auto(GStrv) dirs = g_strsplit(self->additional_directories, ",", -1);
		g_autoptr(GString) roots = g_string_new("sandbox_workspace_write.writable_roots=[");
		guint count = 0;
		guint i;

		for (i = 0; dirs[i] != NULL; i++)
		{
			g_autofree gchar *root = NULL;

			g_strstrip(dirs[i]);
			if (*dirs[i] == '\0') continue;
			root = codex_writable_root(self, dirs[i]);
			if (root == NULL) return NULL;
			g_string_append_printf(roots, "%s\"%s\"", count++ > 0 ? "," : "", root);
		}
		g_string_append_c(roots, ']');
		if (count > 0)
		{
			arg(args, "-c");
			arg(args, roots->str);
		}
	}
	arg(args, "app-server");
	g_ptr_array_add(args, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&args), FALSE);
}

/* app-server's command line never names the conversation. */
static guint
codex_kept_skip(const gchar *word)
{
	(void)word;
	return 0;
}

/*
 * The first line for a process kept from the last turn: which threads does
 * it have open?  The answer shows it is alive and whether the thread has
 * to be resumed, and asks nothing of the model.
 */
static gchar *
codex_warm_input(AiCliClient *client)
{
	g_autoptr(JsonNode) params = json_node_new(JSON_NODE_OBJECT);

	(void)client;
	json_node_take_object(params, json_object_new());
	return codex_rpc_request_line(CODEX_RPC_WARM, "thread/loaded/list", params);
}

/* The plan was never taken from pending_rpc, so a cold start finds it there. */
static void
codex_cold_input(AiCliClient *client)
{
	(void)client;
}

/*
 * Whether this run's process is kept, and for a turn planned how: the
 * thread's settings (model, directory, sandbox, policy) are in the
 * protocol, not in argv, so they are part of what has to match.
 */
static void
codex_plan_keep(AiCodexCliClient *self, CodexRpc *rpc, gboolean experimental)
{
	AiCliClient *client = AI_CLI_CLIENT(self);
	g_autoptr(JsonNode) settings = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *detail = NULL;

	if (!self->keep_process)
	{
		ai_cli_client_keep_process(client, NULL, 0);
		return;
	}
	settings = json_node_copy(rpc->thread_params);
	json_object_remove_member(json_node_get_object(settings), "threadId");
	json = json_to_string(settings, FALSE);
	detail = g_strdup_printf("%d%s", experimental, json);
	ai_cli_client_set_warm_start(client, codex_warm_input, codex_cold_input,
	                             detail);
	ai_cli_client_keep_process(client, codex_kept_skip,
	                           self->keep_process_idle_ms);
}

/*
 * build_app_server_stdin:
 * @self: a Codex client
 * @prompt: (transfer full): the turn's prompt text
 *
 * Plans the run -- the thread and turn requests, built now from the
 * client's settings so that changing a property mid-turn cannot change a
 * request already decided -- keeps the plan in pending_rpc, and returns
 * the first line to write: initialize.
 *
 * Thread: resumed by id when the client persists sessions and has one
 * (ai_cli_client_get_session_id()); otherwise a new thread, ephemeral
 * when persistence is off.  continue-session without a session id has
 * no app-server equivalent of exec's `resume --last` and starts a new
 * thread.
 *
 * Policy, matching exec's flags: approvalPolicy "never" (exec's
 * --ask-for-approval never) and the sandbox mode, "danger-full-access"
 * under skip-permissions (exec's --dangerously-bypass-approvals-and-
 * sandbox).
 *
 * When somebody listens for AiInteractive::interaction, or an access mode
 * was chosen, the policy is the one that asks instead:
 *
 *   supervised    untrusted (all but known-safe commands), read-only
 *   accept-edits  on-request, workspace-write: codex's sandbox keeps what
 *                 runs unasked inside the workspace and off the network
 *   auto          on-request with codex's own reviewer, workspace-write
 *   full-access   never, danger-full-access
 *   plan          never, read-only, in codex's plan collaboration mode
 *   (not chosen)  on-request with the sandbox property's sandbox
 *
 * With nobody listening, supervised and accept-edits stay at "never":
 * what would have been asked is refused by the sandbox.
 *
 * Returns: (transfer full): the initialize request line
 */
static gchar *
build_app_server_stdin(AiCodexCliClient *self, gchar *prompt)
{
	AiCliClient *client = AI_CLI_CLIENT(self);
	g_autofree gchar *text = prompt;
	g_autofree gchar *version = g_strdup_printf("%d.%d.%d", AI_VERSION_MAJOR,
	                                            AI_VERSION_MINOR, AI_VERSION_MICRO);
	g_autoptr(JsonBuilder) init = json_builder_new();
	g_autoptr(JsonBuilder) thread = json_builder_new();
	g_autoptr(JsonBuilder) turn = json_builder_new();
	g_autoptr(JsonNode) init_params = NULL;
	const gchar *session = ai_cli_client_get_session_id(client);
	const gchar *cwd = ai_cli_client_get_working_directory(client);
	const gchar *effort = ai_cli_client_get_effort_level(client);
	gboolean persist = ai_cli_client_get_session_persistence(client);
	gboolean resume = persist && session != NULL && *session != '\0';
	CodexRpc *rpc = g_new0(CodexRpc, 1);
	AiPermissionMode mode = ai_cli_client_get_access_mode(client);
	gboolean experimental;
	const gchar *policy = "never";

	rpc->asks = ai_cli_client_asks_internal(client, self->skip_permissions);
	rpc->items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                   codex_node_free);
	if (!self->skip_permissions && mode == AI_PERMISSION_MODE_AUTO)
		policy = "on-request";
	else if (rpc->asks && mode == AI_PERMISSION_MODE_SUPERVISED)
		policy = "untrusted";
	else if (rpc->asks && mode != AI_PERMISSION_MODE_PLAN)
		policy = "on-request";
	experimental = rpc->asks || mode != AI_PERMISSION_MODE_DEFAULT;

	rpc->next_id = CODEX_RPC_FIRST_STEER;
	rpc->persist = persist;
	rpc->skip_permissions = self->skip_permissions;
	rpc->streamed_items = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	/*
	 * initialize: who we are.  experimentalApi only when the run uses
	 * something marked so: requestUserInput, collaborationMode.
	 */
	json_builder_begin_object(init);
	json_builder_set_member_name(init, "clientInfo");
	json_builder_begin_object(init);
	json_builder_set_member_name(init, "name");
	json_builder_add_string_value(init, "ai-glib");
	json_builder_set_member_name(init, "title");
	json_builder_add_string_value(init, "ai-glib");
	json_builder_set_member_name(init, "version");
	json_builder_add_string_value(init, version);
	json_builder_end_object(init);
	if (experimental)
	{
		json_builder_set_member_name(init, "capabilities");
		json_builder_begin_object(init);
		json_builder_set_member_name(init, "experimentalApi");
		json_builder_add_boolean_value(init, TRUE);
		json_builder_end_object(init);
	}
	json_builder_end_object(init);
	init_params = json_builder_get_root(init);

	/* thread/start or thread/resume: where, with what, under which policy. */
	rpc->thread_method = g_strdup(resume ? "thread/resume" : "thread/start");
	json_builder_begin_object(thread);
	if (resume)
	{
		json_builder_set_member_name(thread, "threadId");
		json_builder_add_string_value(thread, session);
	}
	json_builder_set_member_name(thread, "model");
	json_builder_add_string_value(thread, ai_cli_client_get_model(client));
	if (cwd != NULL && *cwd != '\0')
	{
		json_builder_set_member_name(thread, "cwd");
		json_builder_add_string_value(thread, cwd);
	}
	json_builder_set_member_name(thread, "approvalPolicy");
	json_builder_add_string_value(thread, policy);
	if ((mode != AI_PERMISSION_MODE_DEFAULT || rpc->asks) && !self->skip_permissions)
	{
		/* Said both ways: a resumed thread remembers the last one, and
		 * one that was in auto would go on deciding for the person. */
		json_builder_set_member_name(thread, "approvalsReviewer");
		json_builder_add_string_value(thread,
			mode == AI_PERMISSION_MODE_AUTO ? "auto_review" : "user");
	}
	json_builder_set_member_name(thread, "sandbox");
	json_builder_add_string_value(thread, self->skip_permissions ? "danger-full-access"
	                              : self->sandbox != NULL ? self->sandbox : "read-only");
	if (!resume && !persist)
	{
		json_builder_set_member_name(thread, "ephemeral");
		json_builder_add_boolean_value(thread, TRUE);
	}
	json_builder_end_object(thread);
	rpc->thread_params = json_builder_get_root(thread);

	/* turn/start: the prompt, the images, the effort; threadId comes later. */
	json_builder_begin_object(turn);
	codex_rpc_add_input(turn, text, self->image_files);
	if (effort != NULL && *effort != '\0')
	{
		json_builder_set_member_name(turn, "effort");
		json_builder_add_string_value(turn, effort);
	}
	if (mode != AI_PERMISSION_MODE_DEFAULT)
	{
		/* Sticky in the thread, so leaving plan mode is said too. */
		json_builder_set_member_name(turn, "collaborationMode");
		json_builder_begin_object(turn);
		json_builder_set_member_name(turn, "mode");
		json_builder_add_string_value(turn,
			mode == AI_PERMISSION_MODE_PLAN ? "plan" : "default");
		json_builder_set_member_name(turn, "settings");
		json_builder_begin_object(turn);
		json_builder_set_member_name(turn, "model");
		json_builder_add_string_value(turn, ai_cli_client_get_model(client));
		if (effort != NULL && *effort != '\0')
		{
			json_builder_set_member_name(turn, "reasoning_effort");
			json_builder_add_string_value(turn, effort);
		}
		json_builder_set_member_name(turn, "developer_instructions");
		json_builder_add_null_value(turn);
		json_builder_end_object(turn);
		json_builder_end_object(turn);
	}
	json_builder_end_object(turn);
	rpc->turn_params = json_builder_get_root(turn);

	g_clear_pointer(&self->pending_rpc, codex_rpc_free);
	self->pending_rpc = rpc;

	codex_plan_keep(self, rpc, experimental);

	return codex_rpc_request_line(CODEX_RPC_INITIALIZE, "initialize", init_params);
}

/* The exec tool names, so the view layer styles both transports alike. */
static const gchar *
codex_tool_name(const gchar *item_type)
{
	if (g_strcmp0(item_type, "commandExecution") == 0) return "command_execution";
	if (g_strcmp0(item_type, "fileChange") == 0) return "file_change";
	if (g_strcmp0(item_type, "mcpToolCall") == 0) return "mcp_tool_call";
	if (g_strcmp0(item_type, "webSearch") == 0) return "web_search";
	if (g_strcmp0(item_type, "dynamicToolCall") == 0) return "dynamic_tool_call";
	return NULL;
}

/*
 * codex_item_event:
 * @client: the Codex client
 * @params: an item/started or item/completed notification's params
 * @completed: which of the two
 * @rpc: the run
 * @response: the response being built
 * @events: (element-type AiEvent): where events go
 *
 * One ThreadItem's start or end.  Agent messages become response text
 * (their deltas were already streamed, so only an item that sent none
 * is emitted as a delta here); reasoning becomes thinking the same way;
 * commands, file changes, MCP and web-search calls become tool events
 * named as exec names them.  Other item kinds are dropped, as on exec.
 *
 * Returns: %FALSE when the item has no type or id
 */
static gboolean
codex_item_event(AiCliClient *client, JsonObject *params, gboolean completed,
                 CodexRpc *rpc, AiResponse *response, GPtrArray *events)
{
	JsonObject *item = ai_json_get_object(params, "item");
	const gchar *type = ai_json_get_string(item, "type", NULL);
	const gchar *id = ai_json_get_string(item, "id", NULL);
	const gchar *name = codex_tool_name(type);
	gboolean streamed;

	if (type == NULL || id == NULL)
		return FALSE;
	streamed = g_hash_table_contains(rpc->streamed_items, id);

	if (g_str_equal(type, "agentMessage"))
	{
		const gchar *text = ai_json_get_string(item, "text", NULL);

		if (!completed || text == NULL) return TRUE;
		{
			g_autoptr(AiTextContent) block = ai_text_content_new(text);

			ai_response_add_content_block(response, AI_CONTENT_BLOCK(g_steal_pointer(&block)));
		}
		if (!streamed && *text != '\0')
			g_ptr_array_add(events, ai_event_new_text_delta(text));
	}
	else if (g_str_equal(type, "reasoning"))
	{
		JsonArray *parts;
		g_autoptr(GString) text = g_string_new(NULL);
		guint i;

		if (!completed || streamed) return TRUE;
		parts = ai_json_get_array(item, "summary");
		if (parts == NULL || json_array_get_length(parts) == 0)
			parts = ai_json_get_array(item, "content");
		for (i = 0; parts != NULL && i < json_array_get_length(parts); i++)
		{
			const gchar *part = ai_json_array_get_string(parts, i, NULL);

			if (part == NULL) continue;
			if (text->len > 0) g_string_append(text, "\n\n");
			g_string_append(text, part);
		}
		if (text->len > 0)
			g_ptr_array_add(events, ai_event_new_thinking_delta(text->str));
	}
	else if (g_str_equal(type, "plan"))
	{
		const gchar *text = ai_json_get_string(item, "text", NULL);
		g_autoptr(AiPlan) plan = NULL;
		g_autoptr(AiTextContent) block = NULL;

		/* The plan is the turn's answer: it is in the reply as well. */
		if (!completed || text == NULL || *text == '\0') return TRUE;
		plan = ai_plan_new(id, text, TRUE);
		block = ai_text_content_new(text);
		ai_response_add_content_block(response, AI_CONTENT_BLOCK(g_steal_pointer(&block)));
		g_ptr_array_add(events, ai_event_new_plan_proposed(plan));
	}
	else if (name != NULL)
	{
		JsonNode *node = ai_json_get_node(params, "item");
		g_autoptr(AiToolUse) tool = NULL;

		if (completed && g_str_equal(name, "file_change"))
			capture_file_changes(client, item);
		tool = ai_tool_use_new(id, name, node);
		if (!completed)
		{
			g_ptr_array_add(events, ai_event_new_tool_started(tool));
		}
		else
		{
			g_autofree gchar *serialized = json_to_string(node, FALSE);
			const gchar *status = ai_json_get_string(item, "status", "");
			JsonObject *failure = ai_json_get_object(item, "error");
			const gchar *output = ai_json_get_string(item, "aggregatedOutput", NULL);
			gboolean failed = g_str_equal(status, "failed") ||
			                  g_str_equal(status, "declined") ||
			                  ai_json_get_int(item, "exitCode", 0) != 0 ||
			                  failure != NULL;
			g_autoptr(AiToolResult) result = NULL;

			if (output == NULL && failure != NULL)
				output = ai_json_get_string(failure, "message", NULL);
			result = ai_tool_result_new_with_name(id, name,
			                                      output != NULL ? output : serialized,
			                                      failed);
			g_ptr_array_add(events, ai_event_new_tool_finished(tool, result));
		}
	}
	return TRUE;
}

/*
 * codex_turn_error:
 * @turn_error: (nullable): a TurnError {message, codexErrorInfo, ...}
 * @fallback: the sentence to use when codex gave none
 * @error: return location
 *
 * Why a turn failed, classified the way exec's turn.failed is: the
 * message through codex's limit phrase table first, so a usage limit,
 * a 429 and a lapsed login read the same on both transports.  When the
 * words match no phrase but codex said what kind of failure it was --
 * codexErrorInfo usageLimitExceeded, rateLimitExceeded, unauthorized, or
 * a retry limit on HTTP 429 -- that structured code decides, and the
 * error still takes ai_cli_limit_classify()'s shape (a one-row table
 * whose needle is the message itself).  Anything else is
 * AI_ERROR_CLI_EXECUTION, which the base reclassifies once more on the
 * way out (harmless: it then leaves a classified error alone).
 */
static void
codex_turn_error(JsonObject *turn_error, const gchar *fallback, GError **error)
{
	const gchar *raw = ai_json_get_string(turn_error, "message", NULL);
	g_autofree gchar *text = codex_error_text(raw);
	const gchar *said = text != NULL ? text : fallback;
	JsonNode *info = ai_json_get_node(turn_error, "codexErrorInfo");
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	const gchar *kind = NULL;
	AiError code = 0;

	if (ai_cli_limit_classify(codex_limit_patterns, "codex", said, now, error))
		return;

	/* codexErrorInfo is a bare string or a one-member object. */
	if (info != NULL && JSON_NODE_HOLDS_VALUE(info) &&
	    json_node_get_value_type(info) == G_TYPE_STRING)
	{
		kind = json_node_get_string(info);
	}
	else if (info != NULL && JSON_NODE_HOLDS_OBJECT(info))
	{
		JsonObject *object = json_node_get_object(info);
		JsonObject *attempts = ai_json_get_object(object, "responseTooManyFailedAttempts");

		if (attempts != NULL && ai_json_get_int(attempts, "httpStatusCode", 0) == 429)
			code = AI_ERROR_RATE_LIMITED;
	}
	if (g_strcmp0(kind, "usageLimitExceeded") == 0) code = AI_ERROR_SESSION_LIMIT;
	else if (g_strcmp0(kind, "rateLimitExceeded") == 0) code = AI_ERROR_RATE_LIMITED;
	else if (g_strcmp0(kind, "unauthorized") == 0) code = AI_ERROR_INVALID_API_KEY;

	if (code != 0)
	{
		const AiCliLimitPattern structured[] = { { code, said }, { 0, NULL } };

		if (ai_cli_limit_classify(structured, "codex", said, now, error))
			return;
	}
	g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION, "%s", said);
}

/* A failed handshake step: the whole run fails, with codex's words. */
static gboolean
codex_rpc_step_failed(const gchar *step, JsonObject *failure, GError **error)
{
	const gchar *message = ai_json_get_string(failure, "message", "no message");

	g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
	            "codex app-server refused %s: %s", step, message);
	return FALSE;
}

/*
 * codex_resolve_steer:
 * @channel: the run's channel
 * @rpc: the run
 * @id: the response's id
 * @obj: the response
 *
 * The answer to a turn/steer.  A result is DELIVERED: app-server answers
 * success only after core took the input (SteerSubmission::Steered in
 * turn_processor.rs).  An error is REFUSED, because every error path
 * there returns before or instead of submitting: invalid_request (-32600)
 * for "no active turn to steer", "expected active turn id `x` but found
 * `y`", "cannot steer a review/compact turn", an empty input, a server
 * that is draining; -32601 from an app-server too old to know the
 * method.  The one exception is an internal error (-32603, "failed to
 * steer turn: ..."), raised by the core call itself, which cannot be
 * shown not to have taken the words: INDETERMINATE, never a replay.
 *
 * Ids the channel never sent as steers are ignored by it.
 */
static void
codex_resolve_steer(AiCliSteerChannel *channel, gint64 id, JsonObject *obj)
{
	g_autofree gchar *key = g_strdup_printf("%" G_GINT64_FORMAT, id);
	JsonObject *failure = ai_json_get_object(obj, "error");
	const gchar *message;
	gint64 code;
	AiSteerError reason = AI_STEER_ERROR_NOT_STEERABLE;

	if (failure == NULL)
	{
		ai_cli_steer_channel_resolve(channel, key, AI_STEER_DELIVERED, NULL);
		return;
	}

	code = ai_json_get_int(failure, "code", 0);
	message = ai_json_get_string(failure, "message", "turn/steer failed");
	if (code == CODEX_RPC_INTERNAL_ERROR)
	{
		ai_cli_steer_channel_resolve(channel, key, AI_STEER_INDETERMINATE, NULL);
		return;
	}
	if (strstr(message, "expected active turn id") != NULL)
		reason = AI_STEER_ERROR_TURN_MISMATCH;
	else if (strstr(message, "no active turn") != NULL)
		reason = AI_STEER_ERROR_NO_ACTIVE_TURN;
	ai_cli_steer_channel_resolve(channel, key, AI_STEER_REFUSED,
	                             g_error_new(AI_STEER_ERROR, reason,
	                                         "codex refused the steer: %s", message));
}

/* ================================================================
 * Requests put to a person
 * ================================================================ */

/* Which answer a request takes. */
typedef enum
{
	CODEX_ASK_COMMAND,      /* {"decision": ...} */
	CODEX_ASK_LEGACY,       /* the same, in the v1 words */
	CODEX_ASK_PERMISSIONS,  /* {"permissions": ..., "scope": ...} */
	CODEX_ASK_QUESTIONS,    /* {"answers": {id: {"answers": [...]}}} */
	CODEX_ASK_ELICITATION   /* {"action": ..., "content": ...} */
} CodexAskKind;

typedef struct
{
	CodexAskKind  kind;
	JsonNode     *id;
	JsonNode     *permissions;   /* as asked for, echoed when granted */
	gboolean      can_session;
	gboolean      can_cancel;
} CodexAsk;

static void
codex_ask_free(gpointer data)
{
	CodexAsk *ask = data;

	json_node_unref(ask->id);
	g_clear_pointer(&ask->permissions, json_node_unref);
	g_free(ask);
}

/* Whether @decision is in @available, which older servers do not send. */
static gboolean
codex_decision_offered(JsonArray *available, const gchar *decision)
{
	guint i;

	if (available == NULL)
		return TRUE;
	for (i = 0; i < json_array_get_length(available); i++)
		if (g_strcmp0(ai_json_array_get_string(available, i, NULL), decision) == 0)
			return TRUE;
	return FALSE;
}

/* A refusal codex has no words for goes in as a steer behind it. */
static void
codex_send_feedback(AiCliSteerChannel *channel, const gchar *feedback)
{
	CodexRpc *rpc = ai_cli_steer_channel_get_data(channel);
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) params = NULL;
	g_autofree gchar *line = NULL;

	if (feedback == NULL || rpc == NULL || rpc->turn_done ||
	    rpc->thread_id == NULL || rpc->turn_id == NULL)
		return;
	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "threadId");
	json_builder_add_string_value(builder, rpc->thread_id);
	json_builder_set_member_name(builder, "expectedTurnId");
	json_builder_add_string_value(builder, rpc->turn_id);
	codex_rpc_add_input(builder, feedback, NULL);
	json_builder_end_object(builder);
	params = json_builder_get_root(builder);
	line = codex_rpc_request_line(rpc->next_id++, "turn/steer", params);
	ai_cli_steer_channel_write(channel, line);
}

/* {"denied": {"rejection": WHY}}, the v1 refusal that says why. */
static JsonNode *
codex_legacy_denial(const gchar *why)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "decision");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "denied");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "rejection");
	json_builder_add_string_value(builder,
		why != NULL ? why : "The user refused this.");
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

/*
 * codex_ask_reply:
 *
 * The line that answers codex.  Anything but an explicit yes is a no, and
 * a question nobody can answer any more is the protocol's "cancel", which
 * also ends the turn.
 */
static gchar *
codex_ask_reply(AiCliSteerChannel *channel, AiInteraction *interaction, gpointer data)
{
	CodexAsk *ask = data;
	AiInteractionChoice choice = ai_interaction_get_choice(interaction);
	gboolean answered = ai_interaction_get_state(interaction) == AI_INTERACTION_ANSWERED;
	gboolean session = choice == AI_INTERACTION_CHOICE_ALLOW_SESSION;
	gboolean allowed = answered &&
		(choice == AI_INTERACTION_CHOICE_ALLOW_ONCE || session ||
		 choice == AI_INTERACTION_CHOICE_ALLOW_ALWAYS);
	const gchar *feedback = ai_interaction_get_feedback(interaction);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

	switch (ask->kind)
	{
		case CODEX_ASK_COMMAND:
		{
			const gchar *decision = "decline";
			g_autofree gchar *line = NULL;

			if (allowed)
				decision = session && ask->can_session ? "acceptForSession" : "accept";
			else if (!answered && ask->can_cancel)
				decision = "cancel";
			line = codex_rpc_result_line(ask->id, codex_rpc_decision(decision));
			if (answered && !allowed && feedback != NULL)
			{
				/* In the order codex has to read them. */
				ai_cli_steer_channel_write(channel, line);
				codex_send_feedback(channel, feedback);
				return NULL;
			}
			return (gchar *)g_steal_pointer(&line);
		}

		case CODEX_ASK_LEGACY:
			if (allowed)
				return codex_rpc_result_line(ask->id, codex_rpc_decision(
					session ? "approved_for_session" : "approved"));
			if (!answered)
				return codex_rpc_result_line(ask->id, codex_rpc_decision("abort"));
			return codex_rpc_result_line(ask->id, codex_legacy_denial(feedback));

		case CODEX_ASK_PERMISSIONS:
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "permissions");
			if (allowed)
			{
				json_builder_add_value(builder, json_node_copy(ask->permissions));
			}
			else
			{
				json_builder_begin_object(builder);
				json_builder_end_object(builder);
			}
			json_builder_set_member_name(builder, "scope");
			json_builder_add_string_value(builder, allowed && session ? "session" : "turn");
			json_builder_end_object(builder);
			break;

		case CODEX_ASK_QUESTIONS:
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "answers");
			json_builder_begin_object(builder);
			for (i = 0; allowed && i < ai_interaction_get_n_questions(interaction); i++)
			{
				const gchar * const *values = ai_interaction_answer_internal(interaction, i);
				guint j;

				json_builder_set_member_name(builder,
					ai_interaction_question_id_internal(interaction, i));
				json_builder_begin_object(builder);
				json_builder_set_member_name(builder, "answers");
				json_builder_begin_array(builder);
				for (j = 0; values != NULL && values[j] != NULL; j++)
					json_builder_add_string_value(builder, values[j]);
				json_builder_end_array(builder);
				json_builder_end_object(builder);
			}
			json_builder_end_object(builder);
			json_builder_end_object(builder);
			break;

		case CODEX_ASK_ELICITATION:
		default:
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "action");
			json_builder_add_string_value(builder,
				allowed ? "accept" : answered ? "decline" : "cancel");
			if (allowed)
			{
				JsonNode *form = ai_interaction_form_internal(interaction);

				json_builder_set_member_name(builder, "content");
				if (form != NULL)
				{
					json_builder_add_value(builder, json_node_copy(form));
				}
				else
				{
					json_builder_begin_object(builder);
					json_builder_end_object(builder);
				}
			}
			json_builder_end_object(builder);
			break;
	}
	return codex_rpc_result_line(ask->id, json_builder_get_root(builder));
}

/* The answers a permission offers, in the order they are shown. */
static void
codex_ask_options(AiInteraction *interaction, gboolean session, gboolean feedback)
{
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow once", NULL);
	if (session)
		ai_interaction_add_option_internal(interaction,
			AI_INTERACTION_CHOICE_ALLOW_SESSION, "Allow for this session", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	if (feedback)
		ai_interaction_add_option_internal(interaction,
			AI_INTERACTION_CHOICE_DENY_FEEDBACK, "Deny and say why", NULL);
}

/* One file of a patch: where, what happens to it, and the text of it.  A
 * file that is moved is two, or the one it lands on would not be seen. */
static void
codex_ask_change(
	GString     *paths,
	GString     *diff,
	const gchar *path,
	const gchar *kind,
	const gchar *moved_to,
	const gchar *text
){
	g_string_append_printf(paths, "%s%s", paths->len > 0 ? "\n" : "", path);
	if (moved_to != NULL)
		g_string_append_printf(paths, "\n%s", moved_to);
	g_string_append_printf(diff, "--- %s%s%s%s%s%s\n%s\n", path,
	                       kind != NULL ? " (" : "", kind != NULL ? kind : "",
	                       kind != NULL ? ")" : "",
	                       moved_to != NULL ? ", moved to " : "",
	                       moved_to != NULL ? moved_to : "", text);
}

/* The files of a fileChange item, and their diffs, for somebody to read. */
static void
codex_ask_changes(AiInteraction *interaction, JsonObject *item)
{
	gboolean nameless = FALSE;
	JsonArray *changes = ai_json_get_array(item, "changes");
	g_autoptr(GString) paths = g_string_new(NULL);
	g_autoptr(GString) diff = g_string_new(NULL);
	guint i;

	for (i = 0; changes != NULL && i < json_array_get_length(changes); i++)
	{
		JsonObject *change = ai_json_array_get_object(changes, i);
		const gchar *path = ai_json_get_string(change, "path", NULL);
		JsonObject *kind = ai_json_get_object(change, "kind");

		if (path == NULL)
		{
			nameless = TRUE;
			continue;
		}
		codex_ask_change(paths, diff, path,
			ai_json_get_string(kind, "type", ai_json_get_string(change, "kind", NULL)),
			ai_json_get_string(kind, "move_path", ai_json_get_string(kind, "movePath", NULL)),
			ai_json_get_string(change, "diff", ""));
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TARGET, paths->str);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DIFF, diff->str);

	/* A change whose files we cannot name is not one to remember. */
	if (paths->len == 0 || nameless)
		ai_interaction_set_unrepeatable_internal(interaction);
}

/* The v1 patch approval has the changes in it: {path: {type, ...}}. */
static void
codex_ask_legacy_changes(AiInteraction *interaction, JsonObject *changes)
{
	g_autoptr(GList) names = changes != NULL ? json_object_get_members(changes) : NULL;
	g_autoptr(GString) paths = g_string_new(NULL);
	g_autoptr(GString) diff = g_string_new(NULL);
	GList *l;

	for (l = names; l != NULL; l = l->next)
	{
		JsonObject *change = ai_json_get_object(changes, l->data);
		const gchar *text = ai_json_get_string(change, "unified_diff",
			ai_json_get_string(change, "content", ""));

		codex_ask_change(paths, diff, l->data, ai_json_get_string(change, "type", "?"),
		                 ai_json_get_string(change, "move_path", NULL), text);
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TARGET, paths->str);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DIFF, diff->str);
}

/* codex's reason, and @more on its own paragraph. */
static void
codex_ask_detail(AiInteraction *interaction, const gchar *reason, const gchar *more)
{
	g_autofree gchar *text = g_strconcat(
		reason != NULL ? reason : "",
		reason != NULL && more != NULL ? "\n\n" : "",
		more != NULL ? more : "", NULL);

	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DETAIL, text);
}

/* item/commandExecution/requestApproval */
static AiInteraction *
codex_ask_command(CodexRpc *rpc, JsonObject *params, CodexAsk *ask)
{
	AiInteraction *interaction = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
	const gchar *item_id = ai_json_get_string(params, "itemId", NULL);
	JsonNode *known = item_id != NULL ? g_hash_table_lookup(rpc->items, item_id) : NULL;
	JsonObject *item = known != NULL && JSON_NODE_HOLDS_OBJECT(known)
		? json_node_get_object(known) : NULL;
	JsonArray *available = ai_json_get_array(params, "availableDecisions");
	JsonObject *network = ai_json_get_object(params, "networkApprovalContext");
	JsonNode *extra = ai_json_get_node(params, "additionalPermissions");
	const gchar *command = ai_json_get_string(params, "command",
		ai_json_get_string(item, "command", NULL));
	const gchar *title = "Run this command?";
	g_autofree gchar *more = NULL;
	gboolean stdin_write = g_strcmp0(ai_json_get_string(params, "kind", NULL),
	                                 "writeStdin") == 0;

	ask->kind = CODEX_ASK_COMMAND;
	ask->can_session = codex_decision_offered(available, "acceptForSession");
	ask->can_cancel = codex_decision_offered(available, "cancel");

	if (network != NULL)
	{
		title = "Let this command use the network?";
		more = g_strdup_printf("It wants to reach %s (%s).",
			ai_json_get_string(network, "host", "an unnamed host"),
			ai_json_get_string(network, "protocol", "?"));
	}
	else if (extra != NULL)
	{
		g_autofree gchar *json = json_to_string(extra, TRUE);

		title = "Run this command with more access?";
		more = g_strdup_printf("It asks for more than the sandbox gives:\n%s", json);
	}
	else if (stdin_write)
	{
		title = "Type into the running command?";
	}
	/*
	 * Each of these grants something the command line does not show, and a
	 * command codex did not name cannot be judged twice.
	 */
	if (network != NULL || extra != NULL || stdin_write || command == NULL)
		ai_interaction_set_unrepeatable_internal(interaction);

	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE, title);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, "command_execution");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_COMMAND, command);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_CWD,
		ai_json_get_string(params, "cwd", ai_json_get_string(item, "cwd", NULL)));
	codex_ask_detail(interaction, ai_json_get_string(params, "reason", NULL), more);
	codex_ask_options(interaction, ask->can_session, TRUE);
	return interaction;
}

/* item/fileChange/requestApproval: the item says which files. */
static AiInteraction *
codex_ask_file_change(CodexRpc *rpc, JsonObject *params, CodexAsk *ask)
{
	AiInteraction *interaction = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
	const gchar *item_id = ai_json_get_string(params, "itemId", NULL);
	JsonNode *known = item_id != NULL ? g_hash_table_lookup(rpc->items, item_id) : NULL;
	const gchar *root = ai_json_get_string(params, "grantRoot", NULL);
	g_autofree gchar *more = NULL;

	ask->kind = CODEX_ASK_COMMAND;
	ask->can_session = TRUE;
	ask->can_cancel = TRUE;
	if (root != NULL)
	{
		more = g_strdup_printf("It also asks to write anywhere under %s "
		                       "for the rest of the session.", root);
		ai_interaction_set_unrepeatable_internal(interaction);
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		"Make these changes?");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, "file_change");
	codex_ask_changes(interaction,
		known != NULL && JSON_NODE_HOLDS_OBJECT(known) ? json_node_get_object(known) : NULL);
	codex_ask_detail(interaction, ai_json_get_string(params, "reason", NULL), more);
	codex_ask_options(interaction, TRUE, TRUE);
	return interaction;
}

/* execCommandApproval and applyPatchApproval, which older servers send. */
static AiInteraction *
codex_ask_legacy(JsonObject *params, gboolean patch, CodexAsk *ask)
{
	AiInteraction *interaction = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
	const gchar *root = ai_json_get_string(params, "grantRoot", NULL);
	JsonArray *words = ai_json_get_array(params, "command");
	g_autofree gchar *more = NULL;

	ask->kind = CODEX_ASK_LEGACY;
	ask->can_session = TRUE;
	ask->can_cancel = TRUE;
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		patch ? "Make these changes?" : "Run this command?");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL,
		patch ? "file_change" : "command_execution");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_CWD,
		ai_json_get_string(params, "cwd", NULL));
	if (patch)
	{
		codex_ask_legacy_changes(interaction, ai_json_get_object(params, "fileChanges"));
		if (root != NULL)
		{
			more = g_strdup_printf("It also asks to write anywhere under %s "
			                       "for the rest of the session.", root);
			ai_interaction_set_unrepeatable_internal(interaction);
		}
	}
	else
	{
		g_autoptr(GString) command = g_string_new(NULL);
		guint i;

		/* Quoted, so a word with a space or a ";" in it reads as one word. */
		for (i = 0; words != NULL && i < json_array_get_length(words); i++)
		{
			const gchar *word = ai_json_array_get_string(words, i, "");
			g_autofree gchar *quoted = NULL;
			const gchar *p;
			gboolean plain = *word != '\0';

			for (p = word; *p != '\0' && plain; p++)
				plain = g_ascii_isalnum(*p) || strchr("-_./=:,+@%", *p) != NULL;
			if (!plain)
				quoted = g_shell_quote(word);
			g_string_append_printf(command, "%s%s", command->len > 0 ? " " : "",
			                       quoted != NULL ? quoted : word);
		}
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_COMMAND, command->str);
		if (command->len == 0)
			ai_interaction_set_unrepeatable_internal(interaction);
	}
	codex_ask_detail(interaction, ai_json_get_string(params, "reason", NULL), more);
	codex_ask_options(interaction, TRUE, TRUE);
	return interaction;
}

/* item/permissions/requestApproval: a bigger sandbox, not one command. */
static AiInteraction *
codex_ask_permissions(JsonObject *params, CodexAsk *ask)
{
	AiInteraction *interaction;
	JsonNode *wanted = ai_json_get_node(params, "permissions");
	g_autofree gchar *json = NULL;

	if (wanted == NULL || !JSON_NODE_HOLDS_OBJECT(wanted))
		return NULL;
	interaction = ai_interaction_new_internal(AI_INTERACTION_PERMISSION);
	ask->kind = CODEX_ASK_PERMISSIONS;
	ask->permissions = json_node_copy(wanted);
	json = json_to_string(wanted, TRUE);
	ai_interaction_set_unrepeatable_internal(interaction);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		"Give the agent more access?");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, "request_permissions");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_CWD,
		ai_json_get_string(params, "cwd", NULL));
	codex_ask_detail(interaction, ai_json_get_string(params, "reason", NULL), json);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_ONCE, "Allow for this turn", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_ALLOW_SESSION, "Allow for this session", NULL);
	ai_interaction_add_option_internal(interaction,
		AI_INTERACTION_CHOICE_DENY, "Deny", NULL);
	return interaction;
}

/* item/tool/requestUserInput: the agent's own questions. */
static AiInteraction *
codex_ask_questions(JsonObject *params, CodexAsk *ask)
{
	JsonArray *questions = ai_json_get_array(params, "questions");
	guint count = questions != NULL ? json_array_get_length(questions) : 0;
	AiInteraction *interaction;
	guint i;

	if (count == 0 || count > CODEX_QUESTIONS_MAX)
		return NULL;
	interaction = ai_interaction_new_internal(AI_INTERACTION_QUESTION);
	ask->kind = CODEX_ASK_QUESTIONS;
	for (i = 0; i < count; i++)
	{
		JsonObject *question = ai_json_array_get_object(questions, i);
		JsonArray *options = ai_json_get_array(question, "options");
		const gchar *id = ai_json_get_string(question, "id", NULL);
		guint n_options = options != NULL ? json_array_get_length(options) : 0;
		guint index;
		guint j;

		/* A question we cannot name cannot be answered. */
		if (id == NULL)
		{
			g_object_unref(interaction);
			return NULL;
		}
		index = ai_interaction_add_question_internal(interaction, id,
			ai_json_get_string(question, "header", NULL),
			ai_json_get_string(question, "question", NULL),
			FALSE,
			n_options == 0 || ai_json_get_boolean(question, "isOther", FALSE),
			ai_json_get_boolean(question, "isSecret", FALSE));
		for (j = 0; j < n_options; j++)
		{
			JsonObject *option = ai_json_array_get_object(options, j);

			ai_interaction_add_question_choice_internal(interaction, index,
				ai_json_get_string(option, "label", NULL),
				ai_json_get_string(option, "description", NULL));
		}
	}
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE,
		count == 1 ? "The agent has a question" : "The agent has some questions");
	return interaction;
}

/*
 * mcpServer/elicitation/request.  A form with no fields is a yes or no --
 * codex asks that way about MCP tool calls -- so it is shown as one.  A
 * mode that wants something only codex's own client can produce (a signed
 * proof of the user) is not ours to fake.
 */
static AiInteraction *
codex_ask_elicitation(JsonObject *params, CodexAsk *ask)
{
	const gchar *mode = ai_json_get_string(params, "mode", "");
	const gchar *server = ai_json_get_string(params, "serverName", "An MCP server");
	const gchar *message = ai_json_get_string(params, "message", NULL);
	JsonNode *schema = ai_json_get_node(params, "requestedSchema");
	JsonObject *fields = ai_json_get_object(ai_json_get_object(params, "requestedSchema"),
	                                        "properties");
	g_autofree gchar *title = NULL;
	AiInteraction *interaction;
	gboolean url = g_str_equal(mode, "url");
	gboolean yes_no;

	if (!url && !g_str_equal(mode, "form") && !g_str_equal(mode, "openai/form") &&
	    !g_str_equal(mode, "openaiForm"))
		return NULL;
	if (url && ai_json_get_string(params, "url", NULL) == NULL)
		return NULL;
	yes_no = !url && (fields == NULL || json_object_get_size(fields) == 0);

	ask->kind = CODEX_ASK_ELICITATION;
	interaction = ai_interaction_new_internal(yes_no ? AI_INTERACTION_PERMISSION
	                                                 : AI_INTERACTION_ELICITATION);
	title = g_strdup_printf(url ? "%s wants you to open a page"
	                        : yes_no ? "%s asks for your approval"
	                        : "%s asks for some details", server);
	ai_interaction_set_unrepeatable_internal(interaction);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TITLE, title);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DETAIL, message);
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL, server);
	if (url)
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_URL,
			ai_json_get_string(params, "url", NULL));
	else if (!yes_no)
		ai_interaction_set_schema_internal(interaction, schema);
	else
		codex_ask_options(interaction, FALSE, FALSE);
	return interaction;
}

/*
 * codex_ask:
 * @channel: the run's channel
 * @rpc: the run
 * @obj: a request codex sent
 *
 * Turns the request into an AiInteraction and queues it for whoever
 * listens.  A subagent's request names its own thread; it is shown as
 * that agent's.
 *
 * Returns: %FALSE when it cannot be shown, and so is answered headless
 */
static gboolean
codex_ask(AiCliSteerChannel *channel, CodexRpc *rpc, JsonObject *obj)
{
	JsonNode *id = ai_json_get_node(obj, "id");
	const gchar *method = ai_json_get_string(obj, "method", "");
	JsonObject *params = ai_json_get_object(obj, "params");
	const gchar *thread = ai_json_get_string(params, "threadId",
		ai_json_get_string(params, "conversationId", NULL));
	g_autofree gchar *key = NULL;
	AiInteraction *interaction = NULL;
	CodexAsk *ask;

	if (params == NULL || id == NULL)
		return FALSE;
	ask = g_new0(CodexAsk, 1);
	ask->id = json_node_copy(id);

	if (g_str_equal(method, "item/commandExecution/requestApproval"))
		interaction = codex_ask_command(rpc, params, ask);
	else if (g_str_equal(method, "item/fileChange/requestApproval"))
		interaction = codex_ask_file_change(rpc, params, ask);
	else if (g_str_equal(method, "execCommandApproval") ||
	         g_str_equal(method, "applyPatchApproval"))
		interaction = codex_ask_legacy(params, g_str_equal(method, "applyPatchApproval"), ask);
	else if (g_str_equal(method, "item/permissions/requestApproval"))
		interaction = codex_ask_permissions(params, ask);
	else if (g_str_equal(method, "item/tool/requestUserInput"))
		interaction = codex_ask_questions(params, ask);
	else if (g_str_equal(method, "mcpServer/elicitation/request"))
		interaction = codex_ask_elicitation(params, ask);

	if (interaction == NULL)
	{
		codex_ask_free(ask);
		return FALSE;
	}

	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_SOURCE, "codex-cli");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_TOOL_USE_ID,
		ai_json_get_string(params, "itemId", ai_json_get_string(params, "callId", NULL)));
	if (thread != NULL && rpc->thread_id != NULL && g_strcmp0(thread, rpc->thread_id) != 0)
		ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_AGENT, thread);
	key = json_to_string(id, FALSE);
	ai_cli_steer_channel_ask(channel, interaction, key, codex_ask_reply, ask, codex_ask_free);
	return TRUE;
}

/* app-server can ask; exec has nowhere to send the answer. */
static gboolean
codex_can_ask(AiInteractive *interactive, AiInteractionKind kind)
{
	AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(interactive);

	if (!codex_uses_app_server(self) || self->skip_permissions)
		return FALSE;
	/* A codex plan is the turn's answer: it ends, and the next one begins it. */
	return kind != AI_INTERACTION_PLAN;
}

static const gchar *
codex_ask_refusal(AiInteractive *interactive)
{
	if (!codex_uses_app_server(AI_CODEX_CLI_CLIENT(interactive)))
		return "codex exec cannot ask in the middle of a turn; set transport to app-server.";
	return "Everything is allowed, so codex asks nothing.";
}

static void
interactive_init(AiInteractiveInterface *iface)
{
	iface->can_ask = codex_can_ask;
	iface->refusal = codex_ask_refusal;
}

/*
 * codex_answer_request:
 * @channel: the run's channel
 * @rpc: the run
 * @obj: a request codex sent us
 * @events: (element-type AiEvent): where a notice goes
 *
 * Every server request is answered, or codex waits on it for ever.
 * Approvals are answered the way exec's flags would have decided them:
 * approvalPolicy "never" normally means codex never asks, and if it does
 * anyway the answer is the one exec gives without asking -- decline, or
 * accept under skip-permissions (exec's bypass).  Extra permissions are
 * never granted (an empty profile).  An MCP elicitation asks for input
 * nobody headless can give: declined.  Anything else -- user input, a
 * dynamic tool call (none are registered), token refresh, attestation --
 * is a JSON-RPC error, so codex fails that step instead of hanging.
 *
 * All of that is for a run nobody watches.  When somebody listens for
 * AiInteractive::interaction the request is put to them instead
 * (codex_ask()), and only what cannot be shown falls through to here.
 */
static void
codex_answer_request(AiCliSteerChannel *channel, CodexRpc *rpc, JsonObject *obj,
                     GPtrArray *events)
{
	JsonNode *id = json_object_get_member(obj, "id");
	const gchar *method = ai_json_get_string(obj, "method", "");
	g_autofree gchar *line = NULL;
	const gchar *verdict = NULL;

	if (rpc->asks && ai_cli_steer_channel_can_ask(channel) &&
	    codex_ask(channel, rpc, obj))
		return;

	if (g_str_equal(method, "item/commandExecution/requestApproval") ||
	    g_str_equal(method, "item/fileChange/requestApproval"))
	{
		verdict = rpc->skip_permissions ? "accept" : "decline";
		line = codex_rpc_result_line(id, codex_rpc_decision(verdict));
	}
	else if (g_str_equal(method, "execCommandApproval") ||
	         g_str_equal(method, "applyPatchApproval"))
	{
		verdict = rpc->skip_permissions ? "approved" : "denied";
		line = codex_rpc_result_line(id, codex_rpc_decision(verdict));
	}
	else if (g_str_equal(method, "item/permissions/requestApproval"))
	{
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "permissions");
		json_builder_begin_object(builder);
		json_builder_end_object(builder);
		json_builder_set_member_name(builder, "scope");
		json_builder_add_string_value(builder, "turn");
		json_builder_end_object(builder);
		verdict = "granted nothing";
		line = codex_rpc_result_line(id, json_builder_get_root(builder));
	}
	else if (g_str_equal(method, "mcpServer/elicitation/request"))
	{
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "action");
		json_builder_add_string_value(builder, "decline");
		json_builder_end_object(builder);
		verdict = "decline";
		line = codex_rpc_result_line(id, json_builder_get_root(builder));
	}
	else
	{
		g_autofree gchar *why = g_strdup_printf(
			"ai-glib runs codex headless and does not serve %s", method);

		line = codex_rpc_error_line(id, -32601, why);
	}

	if (verdict != NULL)
	{
		g_autofree gchar *notice = g_strdup_printf("codex asked for %s: %s", method, verdict);

		g_ptr_array_add(events, ai_event_new_status(notice));
	}
	ai_cli_steer_channel_write(channel, line);
}

/* turn/start in @thread_id, which is open in this process. */
static void
codex_start_turn(AiCliSteerChannel *channel, CodexRpc *rpc, const gchar *thread_id)
{
	g_autofree gchar *turn = NULL;
	gchar *held = g_strdup(thread_id);

	g_free(rpc->thread_id);
	rpc->thread_id = held;
	json_object_set_string_member(json_node_get_object(rpc->turn_params),
	                              "threadId", held);
	turn = codex_rpc_request_line(CODEX_RPC_TURN, "turn/start", rpc->turn_params);
	ai_cli_steer_channel_write(channel, turn);
}

/*
 * codex_handle_response:
 * @self: the Codex client
 * @channel: the run's channel
 * @rpc: the run
 * @obj: a response (result or error) to one of our requests
 * @error: return location for the run's failure
 *
 * Moves the handshake on: initialize answered -> initialized and the
 * thread request; thread answered -> turn/start; turn answered -> the
 * turn id a steer must name.  Any other id is a steer's answer.
 *
 * Returns: %FALSE when the run has failed
 */
static gboolean
codex_handle_response(AiCodexCliClient *self, AiCliSteerChannel *channel,
                      CodexRpc *rpc, JsonObject *obj, GError **error)
{
	gint64 id = ai_json_get_int(obj, "id", -1);
	JsonObject *failure = ai_json_get_object(obj, "error");
	JsonObject *result = ai_json_get_object(obj, "result");

	switch (id)
	{
		case CODEX_RPC_WARM:
		{
			/*
			 * A kept process is there.  With the thread still open in it
			 * the turn starts at once; otherwise it is resumed first, as
			 * in a new process.
			 */
			JsonArray *loaded = ai_json_get_array(result, "data");
			const gchar *wanted = ai_cli_client_get_session_id(AI_CLI_CLIENT(self));
			guint i;

			for (i = 0; loaded != NULL && i < json_array_get_length(loaded); i++)
				if (wanted != NULL &&
				    g_strcmp0(ai_json_array_get_string(loaded, i, NULL), wanted) == 0)
				{
					codex_start_turn(channel, rpc, wanted);
					return TRUE;
				}
			{
				g_autofree gchar *thread = codex_rpc_request_line(CODEX_RPC_THREAD,
					rpc->thread_method, rpc->thread_params);

				ai_cli_steer_channel_write(channel, thread);
			}
			return TRUE;
		}

		case CODEX_RPC_INITIALIZE:
		{
			g_autofree gchar *initialized = NULL;
			g_autofree gchar *thread = NULL;

			if (failure != NULL)
				return codex_rpc_step_failed("initialize", failure, error);
			initialized = codex_rpc_request_line(-1, "initialized", NULL);
			thread = codex_rpc_request_line(CODEX_RPC_THREAD, rpc->thread_method,
			                                rpc->thread_params);
			ai_cli_steer_channel_write(channel, initialized);
			ai_cli_steer_channel_write(channel, thread);
			return TRUE;
		}

		case CODEX_RPC_THREAD:
		{
			const gchar *thread_id;

			if (failure != NULL)
			{
				/* A refusal here is often the limit or login itself. */
				codex_turn_error(failure, "codex app-server refused the thread", error);
				return FALSE;
			}
			thread_id = ai_json_get_string(ai_json_get_object(result, "thread"), "id", NULL);
			if (thread_id == NULL || *thread_id == '\0')
			{
				g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
				                    "codex app-server answered the thread request without a thread id");
				return FALSE;
			}
			if (rpc->persist)
				ai_cli_client_set_session_id(AI_CLI_CLIENT(self), thread_id);
			codex_start_turn(channel, rpc, thread_id);
			return TRUE;
		}

		case CODEX_RPC_TURN:
		{
			const gchar *turn_id;

			if (failure != NULL)
			{
				codex_turn_error(failure, "codex app-server refused the turn", error);
				return FALSE;
			}
			turn_id = ai_json_get_string(ai_json_get_object(result, "turn"), "id", NULL);
			if (turn_id != NULL && rpc->turn_id == NULL)
				rpc->turn_id = g_strdup(turn_id);
			/* What the process says from here on is this turn's. */
			ai_cli_stream_prompt_taken();
			return TRUE;
		}

		default:
			if (id >= CODEX_RPC_FIRST_STEER)
				codex_resolve_steer(channel, id, obj);
			return TRUE;
	}
}

/* Puts what the turn has used so far on @response.  Priced one response at
 * a time as they came: the long-context rule is per request (VENTURE #838). */
static void
codex_rpc_usage(CodexRpc *rpc, AiResponse *response)
{
	g_autoptr(AiUsage) usage = ai_usage_new(
		(gint)CLAMP(rpc->input_tokens, 0, G_MAXINT),
		(gint)CLAMP(rpc->output_tokens, 0, G_MAXINT));

	if (rpc->context_tokens > 0)
		ai_usage_set_context(usage, rpc->context_tokens, rpc->context_window);
	ai_response_set_usage(response, usage);
	ai_response_set_cost_micros(response, rpc->cost_unknown ? -1 : rpc->cost_micros);
}

/*
 * codex_turn_completed:
 * @self: the Codex client
 * @channel: the run's channel
 * @rpc: the run
 * @turn: the completed Turn
 * @response: the response being built
 * @events: (element-type AiEvent): where the usage event goes
 * @error: return location for a failed or interrupted turn
 *
 * The end of the turn.  Usage first (summed from the turn's
 * thread/tokenUsage/updated "last" figures, priced like exec's), then the
 * outcome.  Either way the channel settles: no more steers, and stdin
 * closes once nothing is in flight, which is what makes app-server exit.
 *
 * Returns: %FALSE when the turn failed
 */
static gboolean
codex_turn_completed(AiCodexCliClient *self, AiCliSteerChannel *channel, CodexRpc *rpc,
                     JsonObject *turn, AiResponse *response, GPtrArray *events,
                     GError **error)
{
	const gchar *status = ai_json_get_string(turn, "status", "");

	rpc->turn_done = TRUE;
	/*
	 * Kept only from a turn that ended properly with nothing of it still
	 * running: a command left behind, or a subagent, would go on talking
	 * to nobody.
	 */
	if (g_str_equal(status, "completed") && g_hash_table_size(rpc->items) == 0)
		ai_cli_stream_turn_over(TRUE);
	else
		ai_cli_stream_release_process();
	ai_cli_steer_channel_settle(channel);

	if (rpc->have_usage)
	{
		codex_rpc_usage(rpc, response);
		g_ptr_array_add(events, ai_event_new_usage(
			ai_response_get_usage(response),
			ai_response_get_cost_micros(response)));
	}

	if (g_str_equal(status, "completed"))
	{
		ai_response_set_stop_reason(response, AI_STOP_REASON_END_TURN);
		return TRUE;
	}
	if (g_str_equal(status, "interrupted"))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
		                    "codex turn was interrupted");
		return FALSE;
	}
	codex_turn_error(ai_json_get_object(turn, "error"),
	                 self->last_error != NULL ? self->last_error : "Codex turn failed",
	                 error);
	return FALSE;
}

/* What a request about an item will name only by its id. */
static void
codex_track_item(CodexRpc *rpc, const gchar *method, JsonObject *params)
{
	JsonNode *item = ai_json_get_node(params, "item");
	const gchar *id = ai_json_get_string(ai_json_get_object(params, "item"), "id", NULL);

	if (id == NULL)
		return;
	if (g_str_equal(method, "item/completed"))
		g_hash_table_remove(rpc->items, id);
	else if (g_str_equal(method, "item/started") &&
	         g_hash_table_size(rpc->items) < CODEX_ITEMS_MAX)
		g_hash_table_replace(rpc->items, g_strdup(id), json_node_copy(item));
}

/* The checklist codex keeps (its update_plan tool), whole each time. */
static void
codex_plan_updated(JsonObject *params, GPtrArray *events)
{
	JsonArray *steps = ai_json_get_array(params, "plan");
	g_autofree gchar *id = g_strdup_printf("codex-steps-%s",
		ai_json_get_string(params, "turnId", ""));
	g_autoptr(AiPlan) plan = ai_plan_new(id,
		ai_json_get_string(params, "explanation", NULL), FALSE);
	guint i;

	for (i = 0; steps != NULL && i < json_array_get_length(steps); i++)
	{
		JsonObject *step = ai_json_array_get_object(steps, i);
		const gchar *status = ai_json_get_string(step, "status", "pending");

		ai_plan_add_step(plan, ai_json_get_string(step, "step", NULL),
			g_str_equal(status, "completed") ? AI_PLAN_STEP_COMPLETED
			: g_str_equal(status, "inProgress") ? AI_PLAN_STEP_IN_PROGRESS
			: AI_PLAN_STEP_PENDING);
	}
	if (ai_plan_get_n_steps(plan) > 0)
		g_ptr_array_add(events, ai_event_new_plan_proposed(plan));
}

/*
 * codex_handle_notification:
 *
 * Translates one server notification into AiEvent values.  Text arrives
 * as real deltas (item/agentMessage/delta), unlike exec's whole
 * messages.  Notifications for another turn id (none are expected: one
 * process runs one turn) are ignored.
 *
 * Returns: %FALSE when the turn failed
 */
static gboolean
codex_handle_notification(AiCodexCliClient *self, AiCliSteerChannel *channel,
                          CodexRpc *rpc, JsonObject *obj, AiResponse *response,
                          GPtrArray *events, GError **error)
{
	const gchar *method = ai_json_get_string(obj, "method", "");
	JsonObject *params = ai_json_get_object(obj, "params");
	const gchar *turn_id = ai_json_get_string(params, "turnId", NULL);

	/* Before the filter: a subagent's requests are shown too. */
	codex_track_item(rpc, method, params);

	if (turn_id != NULL && rpc->turn_id != NULL && g_strcmp0(turn_id, rpc->turn_id) != 0)
		return TRUE;

	if (g_str_equal(method, "turn/started"))
	{
		const gchar *id = ai_json_get_string(ai_json_get_object(params, "turn"), "id", NULL);

		if (id != NULL && rpc->turn_id == NULL)
			rpc->turn_id = g_strdup(id);
		if (!rpc->stream_started)
		{
			rpc->stream_started = TRUE;
			ai_response_set_stop_reason(response, AI_STOP_REASON_NONE);
			g_ptr_array_add(events, ai_event_new(AI_EVENT_STREAM_START));
		}
	}
	else if (g_str_equal(method, "item/agentMessage/delta") ||
	         g_str_equal(method, "item/reasoning/summaryTextDelta") ||
	         g_str_equal(method, "item/reasoning/textDelta"))
	{
		const gchar *delta = ai_json_get_string(params, "delta", NULL);
		const gchar *item_id = ai_json_get_string(params, "itemId", NULL);

		if (delta == NULL || *delta == '\0') return TRUE;
		if (item_id != NULL)
			g_hash_table_add(rpc->streamed_items, g_strdup(item_id));
		if (g_str_equal(method, "item/agentMessage/delta"))
			g_ptr_array_add(events, ai_event_new_text_delta(delta));
		else
			g_ptr_array_add(events, ai_event_new_thinking_delta(delta));
	}
	else if (g_str_equal(method, "item/commandExecution/outputDelta") ||
	         g_str_equal(method, "item/fileChange/outputDelta"))
	{
		const gchar *delta = ai_json_get_string(params, "delta", NULL);
		const gchar *item_id = ai_json_get_string(params, "itemId", NULL);

		if (delta != NULL && *delta != '\0' && item_id != NULL)
			g_ptr_array_add(events, ai_event_new_tool_output_delta(item_id, delta, NULL));
	}
	else if (g_str_equal(method, "turn/plan/updated"))
	{
		codex_plan_updated(params, events);
	}
	else if (g_str_equal(method, "serverRequest/resolved"))
	{
		/* Answered elsewhere, or no longer needed: take the question down. */
		JsonNode *request = ai_json_get_node(params, "requestId");
		g_autofree gchar *key = request != NULL ? json_to_string(request, FALSE) : NULL;

		ai_cli_steer_channel_retract(channel, key);
	}
	else if (g_str_equal(method, "item/started") || g_str_equal(method, "item/completed"))
	{
		if (!codex_item_event(AI_CLI_CLIENT(self), params,
		                      g_str_equal(method, "item/completed"),
		                      rpc, response, events))
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
			                    "Malformed codex app-server item");
			return FALSE;
		}
	}
	else if (g_str_equal(method, "thread/tokenUsage/updated"))
	{
		JsonObject *last = ai_json_get_object(ai_json_get_object(params, "tokenUsage"), "last");
		JsonObject *total = ai_json_get_object(ai_json_get_object(params, "tokenUsage"), "total");

		/* Not needed here, where "last" is given; kept for a later exec turn
		 * of the same thread, which is told the total alone. */
		if (total != NULL && rpc->thread_id != NULL)
		{
			CodexTokens tokens = { 0, 0, 0, 0 };

			tokens.input = usage_tokens(total, "inputTokens");
			tokens.cached = usage_tokens(total, "cachedInputTokens");
			tokens.cache_write = usage_tokens(total, "cacheWriteInputTokens");
			tokens.output = usage_tokens(total, "outputTokens");
			codex_totals_store(self, rpc->thread_id, &tokens);
		}

		if (last != NULL)
		{
			gint64 input = CLAMP(ai_json_get_int(last, "inputTokens", 0), 0, G_MAXINT);
			gint64 cached = CLAMP(ai_json_get_int(last, "cachedInputTokens", 0), 0, G_MAXINT);
			gint64 output = CLAMP(ai_json_get_int(last, "outputTokens", 0), 0, G_MAXINT);
			/* "last" is one model response's usage, so it is priced as one
			 * request, long-context tier included. */
			gint64 cost = codex_cost_micros(ai_cli_client_get_model(AI_CLI_CLIENT(self)),
			                                (gint)input, (gint)cached, (gint)output, TRUE);

			rpc->have_usage = TRUE;
			/* One response's own counts, so what the context holds now.
			 * ThreadTokenUsage, codex-rs/app-server-protocol. */
			rpc->context_tokens = input + output;
			rpc->context_window = ai_json_get_int(
				ai_json_get_object(params, "tokenUsage"), "modelContextWindow", 0);
			rpc->input_tokens += input;
			rpc->output_tokens += output;
			if (cost < 0)
				rpc->cost_unknown = TRUE;
			else
				rpc->cost_micros = cost > G_MAXINT64 - rpc->cost_micros
					? G_MAXINT64 : rpc->cost_micros + cost;
			/* On the response as it comes: a turn that fails or is
			 * cancelled from here on has used this much. */
			codex_rpc_usage(rpc, response);
		}
	}
	else if (g_str_equal(method, "error"))
	{
		/*
		 * As exec's top-level error: a retry notice or the fault that
		 * the turn's failure will repeat.  Kept so a run that ends with
		 * no turn/completed still says why.
		 */
		g_autofree gchar *text = codex_error_text(
			ai_json_get_string(ai_json_get_object(params, "error"), "message", NULL));

		if (text != NULL)
		{
			g_ptr_array_add(events, ai_event_new_status(text));
			if (!ai_json_get_boolean(params, "willRetry", FALSE))
			{
				g_free(self->last_error);
				self->last_error = g_steal_pointer(&text);
			}
		}
	}
	else if (g_str_equal(method, "warning"))
	{
		const gchar *text = ai_json_get_string(params, "message", NULL);

		if (text != NULL && *text != '\0')
			g_ptr_array_add(events, ai_event_new_status(text));
	}
	else if (g_str_equal(method, "turn/completed"))
	{
		JsonObject *turn = ai_json_get_object(params, "turn");
		const gchar *id = ai_json_get_string(turn, "id", NULL);

		if (rpc->turn_id != NULL && id != NULL && g_strcmp0(id, rpc->turn_id) != 0)
			return TRUE;
		return codex_turn_completed(self, channel, rpc, turn, response, events, error);
	}
	/* Everything else (diffs, hooks, MCP startup, ...) is not an event. */
	return TRUE;
}

/*
 * codex_kept_answered:
 *
 * A line from a process kept from the last turn, before it has answered
 * this turn's first request.  Whatever it says is left over from then; a
 * request among it is refused, so it does not wait for ever.  The plan
 * stays in pending_rpc meanwhile, where a fresh start would look for it.
 *
 * Returns: %TRUE when this is the answer
 */
static gboolean
codex_kept_answered(AiCliSteerChannel *channel, const gchar *line)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *refusal = NULL;
	JsonObject *obj;
	JsonNode *id;

	if (!json_parser_load_from_data(parser, line, -1, NULL) ||
	    (obj = ai_json_root_object(parser)) == NULL)
		return FALSE;
	id = ai_json_get_node(obj, "id");
	if (id == NULL)
		return FALSE;
	if (ai_json_get_string(obj, "method", NULL) == NULL)
	{
		if (ai_json_get_int(obj, "id", -1) != CODEX_RPC_WARM)
			return FALSE;
		ai_cli_stream_prompt_taken();
		return TRUE;
	}
	refusal = codex_rpc_error_line(id, -32600, "that turn is over");
	ai_cli_steer_channel_write(channel, refusal);
	return FALSE;
}

/*
 * parse_app_server_line:
 * @self: the Codex client
 * @line: one line codex wrote, leading space stripped
 * @response: the response being built
 * @events: (element-type AiEvent): where events go
 * @error: return location for the run's failure
 *
 * The parse_stream_events of the app-server transport.  Lines are told
 * apart the JSON-RPC way: method and id is a request to answer, method
 * alone a notification, id alone a response to one of ours.
 *
 * Returns: %FALSE when the run has failed
 */
static gboolean
parse_app_server_line(AiCodexCliClient *self, const gchar *line,
                      AiResponse *response, GPtrArray *events, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	AiCliSteerChannel *channel = ai_cli_steer_current();
	CodexRpc *rpc;
	JsonObject *obj;
	gboolean has_id;
	gboolean has_method;

	/* Without the open stdin there is no way to answer: say so plainly. */
	if (channel == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
		                    "codex app-server needs a streamed run with stdin open");
		return FALSE;
	}
	rpc = ai_cli_steer_channel_get_data(channel);
	if (rpc == NULL && ai_cli_stream_is_stale() &&
	    !codex_kept_answered(channel, line))
		return TRUE;
	if (rpc == NULL)
	{
		rpc = g_steal_pointer(&self->pending_rpc);
		if (rpc == NULL)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
			                    "codex app-server run has no plan");
			return FALSE;
		}
		ai_cli_steer_channel_set_data(channel, rpc, codex_rpc_free);
	}

	if (!json_parser_load_from_data(parser, line, -1, NULL) ||
	    (obj = ai_json_root_object(parser)) == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		                    "Malformed codex app-server message");
		return FALSE;
	}
	has_id = ai_json_get_node(obj, "id") != NULL;
	has_method = ai_json_get_string(obj, "method", NULL) != NULL;

	if (has_method && has_id)
	{
		codex_answer_request(channel, rpc, obj, events);
		return TRUE;
	}
	if (has_method)
		return codex_handle_notification(self, channel, rpc, obj, response, events, error);
	if (has_id)
		return codex_handle_response(self, channel, rpc, obj, error);

	g_set_error_literal(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
	                    "Malformed codex app-server message");
	return FALSE;
}

/*
 * AiSteerable: a steer is a turn/steer request on the open stdin, naming
 * the turn codex is running.  Refused here, before anything is written,
 * while codex has not yet said which turn that is.
 */
static gchar *
codex_build_steer(
	AiCliClient        *client,
	AiCliSteerChannel  *channel,
	const gchar        *text,
	gchar             **ack_key,
	GError            **error
){
	CodexRpc *rpc = ai_cli_steer_channel_get_data(channel);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) params = NULL;
	gint64 id;

	(void)client;

	if (rpc == NULL || rpc->thread_id == NULL || rpc->turn_id == NULL)
	{
		g_set_error_literal(error, AI_STEER_ERROR, AI_STEER_ERROR_NOT_STEERABLE,
		                    "codex has not started the turn yet");
		return NULL;
	}
	if (rpc->turn_done)
	{
		g_set_error_literal(error, AI_STEER_ERROR, AI_STEER_ERROR_NO_ACTIVE_TURN,
		                    "the codex turn has ended");
		return NULL;
	}

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "threadId");
	json_builder_add_string_value(builder, rpc->thread_id);
	json_builder_set_member_name(builder, "expectedTurnId");
	json_builder_add_string_value(builder, rpc->turn_id);
	codex_rpc_add_input(builder, text, NULL);
	json_builder_end_object(builder);
	params = json_builder_get_root(builder);

	id = rpc->next_id++;
	*ack_key = g_strdup_printf("%" G_GINT64_FORMAT, id);
	return codex_rpc_request_line(id, "turn/steer", params);
}

static gboolean
codex_is_steerable(AiSteerable *steerable)
{
	return codex_uses_app_server(AI_CODEX_CLI_CLIENT(steerable));
}

static gchar *
codex_dup_turn_id(AiSteerable *steerable)
{
	return ai_cli_steer_dup_turn_id(AI_CLI_CLIENT(steerable));
}

static void
codex_steer_async(
	AiSteerable         *steerable,
	const gchar         *turn_id,
	const gchar         *text,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(steerable);

	/* app-server answers turn/steer at once, unlike claude's echo, so a
	 * bounded wait is right: silence past it is INDETERMINATE. */
	ai_cli_steer_async(AI_CLI_CLIENT(self), turn_id, text, codex_build_steer,
	                   self->steer_timeout_ms, cancellable, callback, user_data);
}

static AiSteerResult
codex_steer_finish(AiSteerable *steerable, GAsyncResult *result, GError **error)
{
	return ai_cli_steer_finish(AI_CLI_CLIENT(steerable), result, error);
}

/*
 * The class can steer; an instance can only on the app-server transport
 * (is_steerable).  ai_steerable_steer_async() refuses an exec client with
 * AI_STEER_ERROR_NOT_SUPPORTED before any of this runs.
 */
static void
steerable_init(AiSteerableInterface *iface)
{
	iface->can_steer    = TRUE;
	iface->is_steerable = codex_is_steerable;
	iface->dup_turn_id  = codex_dup_turn_id;
	iface->steer_async  = codex_steer_async;
	iface->steer_finish = codex_steer_finish;
}

typedef struct
{
	gboolean    done;
	AiResponse *response;
	GError     *error;
} CodexSyncRun;

static void
on_codex_sync_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	CodexSyncRun *run = user_data;

	run->response = ai_cli_client_stream_run_finish(AI_CLI_CLIENT(source), result,
	                                                &run->error);
	run->done = TRUE;
}

/*
 * codex_chat_sync:
 *
 * exec keeps the base's one-shot pipeline.  app-server cannot write its
 * whole input up front -- turn/start needs the thread id codex answers
 * with -- so the synchronous call runs the streamed protocol on a
 * private main context and waits for it.  A turn running this way is
 * steerable too: a steer from another thread reaches it through that
 * context.
 */
static AiResponse *
codex_chat_sync(AiCliClient *client, GList *messages, GCancellable *cancellable,
                GError **error)
{
	AiCodexCliClient *self = AI_CODEX_CLI_CLIENT(client);
	GMainContext *context;
	CodexSyncRun run = { 0 };

	if (!codex_uses_app_server(self))
		return ai_cli_client_chat_sync_pipeline(client, messages, cancellable, error);

	g_clear_pointer(&self->last_error, g_free);
	context = g_main_context_new();
	g_main_context_push_thread_default(context);
	ai_cli_client_stream_run_async(client, messages, ai_cli_client_get_system_prompt(client),
	                               ai_cli_client_get_max_tokens(client), cancellable,
	                               on_codex_sync_done, &run);
	while (!run.done)
		g_main_context_iteration(context, TRUE);
	g_main_context_pop_thread_default(context);
	g_main_context_unref(context);

	if (run.response == NULL)
	{
		g_propagate_error(error, run.error);
		return NULL;
	}
	if (ai_response_get_stop_reason(run.response) != AI_STOP_REASON_END_TURN)
	{
		set_unfinished_error(self, run.response, error);
		g_object_unref(run.response);
		return NULL;
	}
	return run.response;
}

/* exec never asks and never reviews: it runs or it refuses. */
static const gchar *
codex_mode_check(AiCliClient *client, AiPermissionMode mode)
{
	if (mode == AI_PERMISSION_MODE_AUTO &&
	    !codex_uses_app_server(AI_CODEX_CLI_CLIENT(client)))
		return "codex reviews its own requests only with transport=app-server.";
	return NULL;
}

/* What each permission mode is in this CLI's own settings. */
static const AiCliModeRow codex_cli_modes[] = {
	{ AI_PERMISSION_MODE_SUPERVISED, FALSE, "sandbox", "read-only" },
	{ AI_PERMISSION_MODE_ACCEPT_EDITS, FALSE, "sandbox", "workspace-write" },
	{ AI_PERMISSION_MODE_AUTO, FALSE, "sandbox", "workspace-write" },
	{ AI_PERMISSION_MODE_FULL_ACCESS, TRUE, NULL, NULL },
	{ AI_PERMISSION_MODE_PLAN, FALSE, "sandbox", "read-only" },
	{ AI_PERMISSION_MODE_DEFAULT, FALSE, NULL, NULL }
};

static void
ai_codex_cli_client_class_init(AiCodexCliClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    AiCliClientClass *cli = AI_CLI_CLIENT_CLASS(klass);
    object_class->get_property = get_property;
    object_class->set_property = set_property;
    object_class->finalize = finalize;
    cli->check_exit_status = TRUE;
    cli->takes_images = TRUE;
    cli->endpoint_applied = endpoint_applied;
    ai_cli_client_class_set_endpoint_prepare(cli, codex_endpoint_prepare,
                                             ai_codex_cli_client_prepare_endpoint_finish);
    cli->endpoint_kinds = endpoint_kinds;
    cli->config_dir_env = codex_config_dir_env;
    ai_cli_limit_register(G_TYPE_FROM_CLASS(klass), "codex", codex_limit_patterns);
    ai_cli_client_class_set_modes(cli, codex_cli_modes, codex_mode_check,
    	NULL);
    cli->get_executable_path = get_executable;
    cli->build_argv = build_argv;
    /*
     * can_confine_tools stays FALSE (decided for VENTURE #431).  Codex can
     * turn its shell off (features.shell_tool=false) but nothing removes
     * apply_patch, which edits files on this machine, and its bubblewrap
     * sandbox fences writes, not reads: workspace-write and read-only both
     * still read every file the user can, ~/.ssh included.  Pinning
     * writable_roots to a checkout would leave the agent editing the host
     * checkout and reading the host, which is the thing confinement is
     * for not doing.  Refused rather than half-confined.
     */
    cli->confine_tools_refusal =
        "codex has no switch that removes apply_patch, which edits files on "
        "this machine, and its sandbox limits writes but still lets it read "
        "every file the user can";
    /*
     * tools-disabled: a one-entry model catalog with no tool in it, plus
     * --disable for the tools codex adds by itself (append_no_tools_args).
     * Checked against codex 0.180.0 and a loopback Responses stub: the
     * request offers no tool, and a call the model makes anyway is
     * answered "unsupported call".  An older codex refuses --web-search
     * and does not start.  See docs/effort-tools-local.org.
     */
    cli->can_disable_tools = TRUE;
    cli->build_stdin = build_stdin;
    cli->parse_json_output = parse_output;
    cli->parse_stream_line = parse_line;
    cli->parse_stream_events = parse_events;
    cli->chat_sync = codex_chat_sync;
    properties[PROP_SANDBOX] = g_param_spec_string("sandbox", "Sandbox",
        "read-only, workspace-write, or danger-full-access; NULL uses read-only",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    properties[PROP_SKIP_PERMISSIONS] = g_param_spec_boolean("skip-permissions", "Skip Permissions",
        "Bypass approvals and sandbox; conflicts with a restrictive explicit sandbox",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    properties[PROP_CONTINUE_SESSION] = g_param_spec_boolean("continue-session", "Continue Session",
        "Resume the latest session when no session-id is set", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    properties[PROP_ADDITIONAL_DIRECTORIES] = g_param_spec_string("additional-directories", "Additional Directories",
        "Comma-separated additional writable directories (--add-dir)", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    properties[PROP_PROFILE] = g_param_spec_string("profile", "Profile",
        "Codex configuration profile", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    properties[PROP_SEARCH] = g_param_spec_boolean("search", "Search",
        "Enable live web search", FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    /**
     * AiCodexCliClient:transport:
     *
     * How codex is run: "exec" (the default) drives `codex exec --json`
     * and cannot be steered; "app-server" drives `codex app-server`
     * (JSON-RPC over stdio, one process per turn) and makes
     * ai_steerable_can_steer() %TRUE, steering a running turn with
     * `turn/steer`.  Any other value fails every turn with
     * %AI_ERROR_INVALID_REQUEST before codex is started.
     *
     * The app-server transport was written from codex's published
     * protocol (openai/codex rust-v0.169.0) and tested against a fake
     * server; see docs/steering.org for how to check it against a real
     * codex.
     */
    properties[PROP_TRANSPORT] = g_param_spec_string("transport", "Transport",
        "exec (default) or app-server; app-server is steerable",
        AI_CODEX_CLI_TRANSPORT_EXEC, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    /**
     * AiCodexCliClient:usage-file:
     *
     * A file of this library's own, written with mode 0600, in which the
     * running token total of each thread is kept.  codex exec reports a
     * thread's total and not the turn's, so the first turn of a thread
     * after the host restarted has no known usage without it.  %NULL (the
     * default) keeps the totals for the life of the process only.
     *
     * Several clients of one process may share it; two processes may not.
     * It is read and written where codex's output is, a few hundred bytes
     * at each turn's start and end.
     *
     * Since: 0.28.0
     */
    properties[PROP_USAGE_FILE] = g_param_spec_string("usage-file", "Usage File",
        "Keeps each thread's running token total across restarts; NULL for none",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    /**
     * AiCodexCliClient:steer-timeout-ms:
     *
     * How long a steer waits for app-server to answer its `turn/steer`
     * request once the request is written.  Silence past it answers
     * %AI_STEER_INDETERMINATE: the request is out and may have been
     * taken.  0 waits until the run ends.
     */
    properties[PROP_STEER_TIMEOUT_MS] = g_param_spec_uint("steer-timeout-ms", "Steer Timeout",
        "Wait for app-server's answer to turn/steer, in milliseconds (0 = until the run ends)",
        0, G_MAXUINT, CODEX_STEER_TIMEOUT_MS_DEFAULT,
        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    /**
     * AiCodexCliClient:keep-process:
     *
     * Whether app-server stays running between turns, so the next one does
     * not wait for it to start.  The next turn uses it while the model,
     * sandbox, permissions, directory, environment and MCP servers are the
     * same and #AiCliClient:session-id is the thread it has open; anything
     * else, and a turn that failed, was cancelled or left something
     * running, starts a new one.  The kept process is asked whether it is
     * still there before the prompt is sent, so no turn is ever begun
     * twice.  Needs #AiCliClient:session-persistence and the app-server
     * transport.  Off by default.
     *
     * Since: 0.32.0
     */
    properties[PROP_KEEP_PROCESS] = g_param_spec_boolean("keep-process", "Keep Process",
        "Keep app-server running between turns", FALSE,
        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    /**
     * AiCodexCliClient:keep-process-idle-ms:
     *
     * How long a kept app-server waits for another turn, in milliseconds;
     * 0 is no limit.
     *
     * Since: 0.32.0
     */
    properties[PROP_KEEP_PROCESS_IDLE_MS] = g_param_spec_uint("keep-process-idle-ms",
        "Keep Process Idle (ms)", "How long a kept app-server waits for another turn",
        0, G_MAXINT, CODEX_KEEP_PROCESS_IDLE_MS,
        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_codex_cli_client_init(AiCodexCliClient *self)
{
    ai_cli_client_set_model(AI_CLI_CLIENT(self), AI_CODEX_CLI_DEFAULT_MODEL);
    self->steer_timeout_ms = CODEX_STEER_TIMEOUT_MS_DEFAULT;
    self->keep_process_idle_ms = CODEX_KEEP_PROCESS_IDLE_MS;
    codex_set_transport(self, AI_CODEX_CLI_TRANSPORT_EXEC);
}

static AiProviderType get_provider_type(AiProvider *p) { (void)p; return AI_PROVIDER_CODEX_CLI; }
static const gchar *get_name(AiProvider *p) { (void)p; return "Codex CLI"; }
static const gchar *get_default_model(AiProvider *p) { (void)p; return AI_CODEX_CLI_DEFAULT_MODEL; }

/* Both asynchronous entry points share the base's cancellable, timeout-aware
 * subprocess pipeline. Codex always returns JSONL, even for buffered chat. */
static void
chat_async(AiProvider *p, GList *messages, const gchar *system, gint max_tokens,
           GList *tools, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    (void)tools;
    g_clear_pointer(&AI_CODEX_CLI_CLIENT(p)->last_error, g_free);
    ai_cli_client_stream_run_async(AI_CLI_CLIENT(p), messages, system, max_tokens, cancellable, callback, data);
}
static AiResponse *
chat_finish(AiProvider *p, GAsyncResult *result, GError **error)
{
    g_autoptr(AiResponse) response = ai_cli_client_stream_run_finish(AI_CLI_CLIENT(p), result, error);
    if (response != NULL && ai_response_get_stop_reason(response) != AI_STOP_REASON_END_TURN)
    {
        GError *local_error = NULL;

        set_unfinished_error(AI_CODEX_CLI_CLIENT(p), response, &local_error);
        ai_cli_limit_reclassify(AI_CLI_CLIENT(p), &local_error);
        g_propagate_error(error, local_error);
        return NULL;
    }
    return g_steal_pointer(&response);
}
static void
stream_async(AiStreamable *p, GList *messages, const gchar *system, gint max_tokens,
             GList *tools, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    chat_async(AI_PROVIDER(p), messages, system, max_tokens, tools, cancellable, callback, data);
}
static AiResponse *
stream_finish(AiStreamable *p, GAsyncResult *result, GError **error)
{
    return chat_finish(AI_PROVIDER(p), result, error);
}
static void free_models(gpointer data) { g_list_free_full(data, g_free); }
static void
list_models_async(AiProvider *provider, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
    const gchar *models[] = { AI_CODEX_CLI_MODEL_GPT_6_ASTRA, AI_CODEX_CLI_MODEL_GPT_6_SOL,
        AI_CODEX_CLI_MODEL_GPT_6_LUNA, AI_CODEX_CLI_MODEL_GPT_5_6_SOL,
        AI_CODEX_CLI_MODEL_GPT_5_6_TERRA, AI_CODEX_CLI_MODEL_GPT_5_6_LUNA, AI_CODEX_CLI_MODEL_GPT_5_5,
        AI_CODEX_CLI_MODEL_GPT_5_4_MINI, AI_CODEX_CLI_MODEL_GPT_5_3_CODEX_SPARK };
    g_autoptr(GTask) task = g_task_new(provider, cancellable, callback, data);
    GList *list = NULL;
    guint i;
    for (i = 0; i < G_N_ELEMENTS(models); i++) list = g_list_append(list, g_strdup(models[i]));
    g_task_return_pointer(task, list, free_models);
}
static GList *
list_models_finish(AiProvider *provider, GAsyncResult *result, GError **error)
{
    (void)provider;
    return g_task_propagate_pointer(G_TASK(result), error);
}
static void
provider_init(AiProviderInterface *iface)
{
    iface->get_provider_type = get_provider_type;
    iface->get_name = get_name;
    iface->get_default_model = get_default_model;
    iface->chat_async = chat_async;
    iface->chat_finish = chat_finish;
    iface->list_models_async = list_models_async;
    iface->list_models_finish = list_models_finish;
}
static void
streamable_init(AiStreamableInterface *iface)
{
    iface->chat_stream_async = stream_async;
    iface->chat_stream_finish = stream_finish;
}

/**
 * ai_codex_cli_client_new:
 *
 * Creates a Codex exec client using saved CLI authentication.
 * CODEX_PATH may override the executable found on PATH.
 *
 * Returns: (transfer full): a new #AiCodexCliClient
 */
AiCodexCliClient *ai_codex_cli_client_new(void)
{ return g_object_new(AI_TYPE_CODEX_CLI_CLIENT, NULL); }
/**
 * ai_codex_cli_client_new_with_config:
 * @config: an #AiConfig
 *
 * Returns: (transfer full): a new #AiCodexCliClient
 */
AiCodexCliClient *ai_codex_cli_client_new_with_config(AiConfig *config)
{ return g_object_new(AI_TYPE_CODEX_CLI_CLIENT, "config", config, NULL); }
/**
 * ai_codex_cli_client_get_sandbox:
 * @self: a Codex client
 * Returns: (nullable): the explicit sandbox policy, or NULL for read-only
 */
const gchar *ai_codex_cli_client_get_sandbox(AiCodexCliClient *self)
{ g_return_val_if_fail(AI_IS_CODEX_CLI_CLIENT(self), NULL); return self->sandbox; }
/**
 * ai_codex_cli_client_set_sandbox:
 * @self: a Codex client
 * @sandbox: (nullable): read-only, workspace-write, or danger-full-access
 *
 * Invalid policies or conflicts with skip-permissions fail before spawning.
 */
void ai_codex_cli_client_set_sandbox(AiCodexCliClient *self, const gchar *sandbox)
{ g_return_if_fail(AI_IS_CODEX_CLI_CLIENT(self)); g_object_set(self, "sandbox", sandbox, NULL); }
/**
 * ai_codex_cli_client_get_skip_permissions:
 * @self: a Codex client
 * Returns: whether approvals and sandbox are bypassed
 */
gboolean ai_codex_cli_client_get_skip_permissions(AiCodexCliClient *self)
{ g_return_val_if_fail(AI_IS_CODEX_CLI_CLIENT(self), FALSE); return self->skip_permissions; }
/**
 * ai_codex_cli_client_set_skip_permissions:
 * @self: a Codex client
 * @skip: whether to bypass approvals and sandbox
 */
void ai_codex_cli_client_set_skip_permissions(AiCodexCliClient *self, gboolean skip)
{ g_return_if_fail(AI_IS_CODEX_CLI_CLIENT(self)); g_object_set(self, "skip-permissions", skip, NULL); }
/**
 * ai_codex_cli_client_get_transport:
 * @self: a Codex client
 *
 * Returns: (transfer none): the transport, "exec" or "app-server"
 */
const gchar *
ai_codex_cli_client_get_transport(AiCodexCliClient *self)
{
	g_return_val_if_fail(AI_IS_CODEX_CLI_CLIENT(self), NULL);
	return self->transport;
}
/**
 * ai_codex_cli_client_set_transport:
 * @self: a Codex client
 * @transport: (nullable): %AI_CODEX_CLI_TRANSPORT_EXEC (the default, also
 *   chosen by %NULL) or %AI_CODEX_CLI_TRANSPORT_APP_SERVER
 *
 * Selects how codex is run; see #AiCodexCliClient:transport.  Set it
 * before a turn starts.  An unknown value fails the next turn with
 * %AI_ERROR_INVALID_REQUEST before codex is started.
 */
void
ai_codex_cli_client_set_transport(AiCodexCliClient *self, const gchar *transport)
{
	g_return_if_fail(AI_IS_CODEX_CLI_CLIENT(self));
	g_object_set(self, "transport", transport, NULL);
}
