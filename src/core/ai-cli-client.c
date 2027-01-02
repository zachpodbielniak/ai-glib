/*
 * ai-cli-client.c - Base client class for CLI-based providers
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-cli-client.h"
#include "core/ai-cli-client-private.h"
#include "core/ai-cli-kept-private.h"
#include "core/ai-cli-limit-private.h"
#include "core/ai-cli-steer-private.h"
#include "core/ai-interactive.h"
#include "core/ai-wire-log-private.h"
#include "model/ai-document-fallback-private.h"
#include "core/ai-error.h"
#include "core/ai-event-source.h"
#include "core/ai-subprocess-util.h"
#include "model/ai-image-content.h"
#include "model/ai-text-content.h"
#include "model/ai-tool-result.h"
#include "model/ai-tool-use.h"
#include "core/ai-json-util.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <glib/gstdio.h>

/* The kernel's cgroup2 superblock magic (linux/magic.h). A writable
 * file named cgroup.procs is not a cgroup, and writing "0" to it must
 * not be treated as having joined one. */
#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

/**
 * ai_cli_client_mcp_config_has_host:
 * @path: (nullable): scoped MCP configuration path
 * @toml: whether the fragment uses Grok's generated TOML subset
 *
 * Recognize the explicit parent callback before granting Claude's host-only
 * permission rule. Ordinary caller MCP files must not authorize an unrelated
 * server merely because it happens to use the reserved ai_host name.
 *
 * Returns: whether ai_host is configured as the local socket bridge
 */
gboolean
ai_cli_client_mcp_config_has_host(const gchar *path, gboolean toml)
{
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GFileInputStream) input = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonObject) toml_host = NULL;
	g_autofree gchar *buffer = NULL;
	JsonObject *root;
	JsonObject *servers;
	JsonObject *host;
	JsonArray *args;
	gsize size;
	const gchar *command;

	if (path == NULL || *path == '\0') return FALSE;
	file = g_file_new_for_path(path);
	/* Configuration must be a regular file, not a device or blocking FIFO. */
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
		G_FILE_QUERY_INFO_NONE, NULL, NULL);
	if (info == NULL || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
		return FALSE;
	input = g_file_read(file, NULL, NULL);
	if (input == NULL) return FALSE;
	buffer = g_malloc(1048577);
	if (!g_input_stream_read_all(G_INPUT_STREAM(input), buffer, 1048577, &size, NULL, NULL) ||
	    size > 1048576)
		return FALSE;
	if (toml)
	{
		/* Generated command/args TOML values deliberately use JSON syntax. */
		g_autoptr(GKeyFile) keyfile = g_key_file_new();
		g_autofree gchar *value = NULL;
		if (!g_key_file_load_from_data(keyfile, buffer, size, G_KEY_FILE_NONE, NULL)) return FALSE;
		toml_host = json_object_new();
		value = g_key_file_get_value(keyfile, "mcp_servers.ai_host", "command", NULL);
		if (value == NULL || !json_parser_load_from_data(parser, value, -1, NULL)) return FALSE;
		json_object_set_member(toml_host, "command", json_node_copy(json_parser_get_root(parser)));
		g_clear_pointer(&value, g_free);
		value = g_key_file_get_value(keyfile, "mcp_servers.ai_host", "args", NULL);
		if (value == NULL || !json_parser_load_from_data(parser, value, -1, NULL)) return FALSE;
		json_object_set_member(toml_host, "args", json_node_copy(json_parser_get_root(parser)));
		host = toml_host;
	}
	else
	{
		if (!json_parser_load_from_data(parser, buffer, (gssize)size, NULL) ||
		    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) return FALSE;
		root = json_node_get_object(json_parser_get_root(parser));
		servers = ai_json_get_object(root, "mcpServers");
		host = servers != NULL ? ai_json_get_object(servers, "ai_host") : NULL;
	}
	if (host == NULL) return FALSE;
	command = ai_json_get_string(host, "command", NULL);
	args = ai_json_get_array(host, "args");
	if (command == NULL || !g_path_is_absolute(command) || args == NULL ||
	    json_array_get_length(args) != 2) return FALSE;
	/* Type-check elements before using JSON-GLib's typed accessors. */
	if (json_node_get_value_type(json_array_get_element(args, 0)) != G_TYPE_STRING ||
	    json_node_get_value_type(json_array_get_element(args, 1)) != G_TYPE_STRING)
		return FALSE;
	return g_str_equal(json_array_get_string_element(args, 0), "--mcp-connect") &&
	       g_path_is_absolute(json_array_get_string_element(args, 1));
}

static void
append_projected_part(GString *out, const gchar *part)
{
    if (part == NULL || part[0] == '\0')
        return;

    if (out->len > 0)
        g_string_append_c(out, '\n');

    g_string_append(out, part);
}

/*
 * Render one canonical message for a CLI's stdin prompt.
 *
 * Text-only messages deliberately retain the historical spelling. Structured
 * blocks gain explicit, deterministic markers so a CLI reached after a
 * provider switch can see the tool exchange that produced the current state.
 */
static gchar *
project_message(AiMessage *message, gboolean multimodal)
{
    g_autoptr(GString) body = NULL;
    g_autoptr(GString) out = NULL;
    GList *iter;
    AiRole role;

    g_return_val_if_fail(AI_IS_MESSAGE(message), NULL);

    body = g_string_new(NULL);

    for (iter = ai_message_get_content_blocks(message);
         iter != NULL;
         iter = iter->next)
    {
        AiContentBlock *block = iter->data;

        if (AI_IS_TEXT_CONTENT(block))
        {
            append_projected_part(
                body, ai_text_content_get_text(AI_TEXT_CONTENT(block)));
        }
        else if (AI_IS_TOOL_USE(block))
        {
            AiToolUse *tool_use = AI_TOOL_USE(block);
            JsonNode *input = ai_tool_use_get_input(tool_use);
            g_autofree gchar *input_json =
                input != NULL ? json_to_string(input, FALSE) : g_strdup("{}");
            g_autofree gchar *part = g_strdup_printf(
                "[Tool call: %s; id=%s; arguments=%s]",
                ai_tool_use_get_name(tool_use) != NULL
                    ? ai_tool_use_get_name(tool_use) : "",
                ai_tool_use_get_id(tool_use) != NULL
                    ? ai_tool_use_get_id(tool_use) : "",
                input_json != NULL ? input_json : "{}");

            append_projected_part(body, part);
        }
        else if (AI_IS_TOOL_RESULT(block))
        {
            AiToolResult *tool_result = AI_TOOL_RESULT(block);
            g_autofree gchar *part = g_strdup_printf(
                "[Tool result: %s; id=%s; error=%s]\n%s\n[End tool result]",
                ai_tool_result_get_tool_name(tool_result) != NULL
                    ? ai_tool_result_get_tool_name(tool_result) : "",
                ai_tool_result_get_tool_use_id(tool_result) != NULL
                    ? ai_tool_result_get_tool_use_id(tool_result) : "",
                ai_tool_result_get_is_error(tool_result) ? "true" : "false",
                ai_tool_result_get_content(tool_result) != NULL
                    ? ai_tool_result_get_content(tool_result) : "");

            append_projected_part(body, part);
        }
        else if (AI_IS_IMAGE_CONTENT(block))
        {
            AiImage *image =
                ai_image_content_get_image(AI_IMAGE_CONTENT(block));
            g_autofree gchar *part = g_strdup_printf(
                "[Image: mime=%s; bytes=%" G_GSIZE_FORMAT
                "%s]",
                image != NULL && ai_image_get_mime_type(image) != NULL
                    ? ai_image_get_mime_type(image) : "unknown",
                image != NULL ? ai_image_get_size(image) : 0,
				multimodal ? "" : "; binary content is not representable in a CLI stdin prompt");

            append_projected_part(body, part);
        }
        else if (AI_IS_DOCUMENT_CONTENT(block))
        {
            g_autofree gchar *part =
                ai_document_content_dup_fallback_internal(AI_DOCUMENT_CONTENT(block));

            append_projected_part(body, part);
        }
    }

    if (body->len == 0)
        return NULL;

    role = ai_message_get_role(message);
    out = g_string_new(NULL);

    switch (role)
    {
        case AI_ROLE_ASSISTANT:
            g_string_append(out, "Previous assistant response: ");
            break;
        case AI_ROLE_SYSTEM:
            g_string_append(out, "Previous system message: ");
            break;
        case AI_ROLE_TOOL:
            g_string_append(out, "Previous tool message: ");
            break;
        case AI_ROLE_USER:
        default:
            break;
    }

    g_string_append_len(out, body->str, body->len);
    return g_string_free(g_steal_pointer(&out), FALSE);
}

/* Text-only wrappers retain the explicit unsupported-image warning. */
gchar *
ai_cli_client_project_message(AiMessage *message)
{
	return project_message(message, FALSE);
}

/* These callers transport the payload separately, so the text marker must
 * not incorrectly tell the model that no image was delivered. */
gchar *
ai_cli_client_project_multimodal_message(AiMessage *message)
{
	return project_message(message, TRUE);
}

/*
 * Private data for AiCliClient.
 */
typedef struct
{
    AiConfig *config;
    gchar    *model;
    gchar    *system_prompt;
    gchar    *executable_path;
    gchar    *session_id;
    gchar    *working_directory;
    gchar    *effort_level;
    gchar    *turn_suffix;     /* NULL: the default; "": none */
    /*
     * Two tables, not one.  Caller env and endpoint env stay separate so
     * that revoking an endpoint cannot strip a variable the caller set;
     * they are merged only at spawn, endpoint last, so a scoped
     * credential wins over a general setting of the same name.
     */
    GHashTable      *environment;      /* utf8 -> utf8, caller's */
    GStrv            base_environ;
    guint            env_epoch;
    AiAgentEndpoint *tool_endpoint;    /* owned, may be NULL */
    gint      max_tokens;
    gint      process_timeout_ms;
    gint      background_wait_ms;
    gboolean  session_persistence;
    gboolean  splits_text_at_tool_use;
    gboolean  portable_context;
    gboolean  fork_session;    /* the next turn resumes as a copy */
    gchar    *config_dir;      /* the account's directory, or NULL */
    gint     *cgroup_procs;
    gboolean  tools_disabled;  /* run with no tools, or refuse to run */
    gboolean  confine_tools;   /* no host shell/file tools, or refuse */
    gchar    *exclusive_mcp;   /* the only MCP config file, or NULL */
    AiUsage  *failed_usage;    /* what the last run used, when it failed */
    gint64    failed_cost;     /* and cost; -1 unknown */
    /*
     * Strong refs on every subprocess spawn returned. Dispose steals
     * the array and kills the live ones from a worker. The lock covers
     * the array and @disposed; the killer thread does not take it.
     */
    GPtrArray *children;
    GMutex     children_lock;
    gboolean   disposed;

    /*
     * The process kept for the next streamed turn; see
     * ai_cli_client_keep_process().  The lock covers @kept and
     * @turn_serial, which counts the turns this client has begun.
     */
    AiCliKeptSkip keep_skip;   /* NULL: every turn starts its own */
    guint         keep_idle_ms;
    AiCliWarmInput warm_input;
    AiCliColdInput cold_input;
    gchar        *keep_detail;
    AiCliKept    *kept;
    guint         turn_serial;

    AiPermissionMode access_mode;  /* DEFAULT: the provider's settings */
    gboolean         applying_mode;
} AiCliClientPrivate;

static void
cgroup_procs_clear(gpointer data)
{
    (void)close(*(gint *)data);
}

static void
cgroup_procs_release(gpointer data)
{
    g_atomic_rc_box_release_full(data, cgroup_procs_clear);
}

/*
 * The event-source interface is implemented on the base rather than on each
 * wrapper, so a subclass gets the ::event signal for free and only has to
 * translate its own wire format.  There are no vfuncs to fill in.
 */
static void ai_cli_client_endpoint_consumer_init(
    AiToolEndpointConsumerInterface *iface);
static void ai_cli_client_steerable_init(AiSteerableInterface *iface);
static void ai_cli_client_interactive_init(AiInteractiveInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiCliClient, ai_cli_client, G_TYPE_OBJECT,
                        G_ADD_PRIVATE(AiCliClient)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_EVENT_SOURCE, NULL)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_TOOL_ENDPOINT_CONSUMER,
                                              ai_cli_client_endpoint_consumer_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_INTERACTIVE,
                                              ai_cli_client_interactive_init)
                        G_IMPLEMENT_INTERFACE(AI_TYPE_STEERABLE,
                                              ai_cli_client_steerable_init))

void
ai_cli_client_mark_portable_context(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->portable_context = TRUE;
}

GList *
ai_cli_client_messages_for_prompt(
    AiCliClient *self,
    GList       *messages
){
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), messages);

    priv = ai_cli_client_get_instance_private(self);

    /*
     * The first turn after a provider switch has no session id and seeds the
     * new native session with the full portable history. Once that CLI
     * returns an id, its own store already contains the seed; send only the
     * newly appended message instead of duplicating the whole conversation.
     */
    if (priv->portable_context
        && priv->session_persistence
        && priv->session_id != NULL
        && priv->session_id[0] != '\0')
    {
        return g_list_last(messages);
    }

    return messages;
}

/*
 * Property IDs.
 */
enum
{
    PROP_0,
    PROP_CONFIG,
    PROP_MODEL,
    PROP_MAX_TOKENS,
    PROP_SYSTEM_PROMPT,
    PROP_EXECUTABLE_PATH,
    PROP_SESSION_ID,
    PROP_SESSION_PERSISTENCE,
    PROP_WORKING_DIRECTORY,
    PROP_EFFORT_LEVEL,
    PROP_PROCESS_TIMEOUT_MS,
    PROP_ENVIRONMENT,
    PROP_BASE_ENVIRON,
    PROP_TOOL_ENDPOINT,
    PROP_BACKGROUND_WAIT_MS,
    PROP_FORK_SESSION,
    PROP_TURN_SUFFIX,
    PROP_TOOLS_DISABLED,
    PROP_CONFINE_TOOLS,
    PROP_EXCLUSIVE_MCP_CONFIG,
    PROP_ACCESS_MODE,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

/*
 * Signal IDs for streaming.
 */
enum
{
    SIGNAL_DELTA,
    SIGNAL_STREAM_START,
    SIGNAL_STREAM_END,
    SIGNAL_TOOL_USE,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static gboolean
ai_cli_client_real_parse_stream_events(
    AiCliClient  *self,
    const gchar  *line,
    AiResponse   *response,
    GPtrArray    *out_events,
    GError      **error
);

static GSubprocess *
ai_cli_client_real_spawn(
    AiCliClient          *self,
    const gchar * const  *argv,
    GSubprocessFlags      flags,
    GError              **error
);

static gpointer
cli_children_kill_thread(gpointer data)
{
    GPtrArray *children = data;
    guint i;

    for (i = 0; i < children->len; i++)
    {
        GSubprocess *proc = g_ptr_array_index(children, i);

        /*
         * A child GLib has reaped can still have left a job in its
         * group (VENTURE #301): kill_tree reaches that through the
         * group recorded at spawn. A tree with nothing left would
         * still start a SIGKILL thread with nothing to signal.
         */
        if (ai_subprocess_tree_alive(proc))
            ai_subprocess_kill_tree(proc, AI_SUBPROCESS_TREE_GRACE_MS);
    }

    g_ptr_array_unref(children);
    return NULL;
}

/*
 * Hand @children to a worker. The worker owns the array. On the rare
 * failure to start the thread, the walk runs here rather than leaking
 * the processes.
 */
static void
cli_children_kill(GPtrArray *children)
{
    GError *error = NULL;
    GThread *thread;

    thread = g_thread_try_new("ai-cli-reap", cli_children_kill_thread,
                              children, &error);
    if (thread == NULL)
    {
        g_message("ai-cli: could not reap CLI children off the caller: %s",
                  error->message);
        g_clear_error(&error);
        cli_children_kill_thread(children);
        return;
    }

    g_thread_unref(thread);
}

static void
ai_cli_client_dispose(GObject *object)
{
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    GPtrArray *children = NULL;
    AiCliKept *kept = NULL;

    g_mutex_lock(&priv->children_lock);
    priv->disposed = TRUE;
    children = g_steal_pointer(&priv->children);
    kept = g_steal_pointer(&priv->kept);
    g_mutex_unlock(&priv->children_lock);

    /* Told first, so a kept CLI ends by itself where it can. */
    if (kept != NULL)
    {
        if (ai_cli_kept_claim(kept))
            ai_cli_kept_let_go(kept);
        ai_cli_kept_unref(kept);
    }

    if (children != NULL)
    {
        if (children->len > 0)
            cli_children_kill(children);
        else
            g_ptr_array_unref(children);
    }

    G_OBJECT_CLASS(ai_cli_client_parent_class)->dispose(object);
}

static void
ai_cli_client_finalize(GObject *object)
{
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    g_clear_pointer(&priv->children, g_ptr_array_unref);
    g_mutex_clear(&priv->children_lock);

    g_clear_object(&priv->config);
    g_clear_pointer(&priv->model, g_free);
    g_clear_pointer(&priv->system_prompt, g_free);
    g_clear_pointer(&priv->executable_path, g_free);
    g_clear_pointer(&priv->session_id, g_free);
    g_clear_pointer(&priv->working_directory, g_free);
    g_clear_pointer(&priv->effort_level, g_free);
    g_clear_pointer(&priv->turn_suffix, g_free);
    g_clear_pointer(&priv->environment, g_hash_table_destroy);
    g_clear_pointer(&priv->base_environ, g_strfreev);
    g_clear_pointer(&priv->tool_endpoint, ai_agent_endpoint_free);
    g_clear_pointer(&priv->config_dir, g_free);
    g_clear_pointer(&priv->failed_usage, ai_usage_free);
    g_clear_pointer(&priv->exclusive_mcp, g_free);
    g_clear_pointer(&priv->cgroup_procs, cgroup_procs_release);
    g_clear_pointer(&priv->keep_detail, g_free);

    G_OBJECT_CLASS(ai_cli_client_parent_class)->finalize(object);
}

static void
ai_cli_client_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    switch (prop_id)
    {
        case PROP_CONFIG:
            g_value_set_object(value, priv->config);
            break;
        case PROP_MODEL:
            g_value_set_string(value, priv->model);
            break;
        case PROP_MAX_TOKENS:
            g_value_set_int(value, priv->max_tokens);
            break;
        case PROP_SYSTEM_PROMPT:
            g_value_set_string(value, priv->system_prompt);
            break;
        case PROP_EXECUTABLE_PATH:
            g_value_set_string(value, priv->executable_path);
            break;
        case PROP_SESSION_ID:
            g_value_set_string(value, priv->session_id);
            break;
        case PROP_SESSION_PERSISTENCE:
            g_value_set_boolean(value, priv->session_persistence);
            break;
        case PROP_WORKING_DIRECTORY:
            g_value_set_string(value, priv->working_directory);
            break;
        case PROP_EFFORT_LEVEL:
            g_value_set_string(value, priv->effort_level);
            break;
        case PROP_PROCESS_TIMEOUT_MS:
            g_value_set_int(value, priv->process_timeout_ms);
            break;
        case PROP_ENVIRONMENT:
            g_value_set_boxed(value, priv->environment);
            break;
        case PROP_BASE_ENVIRON:
            g_value_set_boxed(value, priv->base_environ);
            break;
        case PROP_TOOL_ENDPOINT:
            g_value_set_boxed(value, priv->tool_endpoint);
            break;
        case PROP_BACKGROUND_WAIT_MS:
            g_value_set_int(value, priv->background_wait_ms);
            break;
        case PROP_FORK_SESSION:
            g_value_set_boolean(value, priv->fork_session);
            break;
        case PROP_TURN_SUFFIX:
            g_value_set_string(value, priv->turn_suffix);
            break;
        case PROP_TOOLS_DISABLED:
            g_value_set_boolean(value, priv->tools_disabled);
            break;
        case PROP_CONFINE_TOOLS:
            g_value_set_boolean(value, priv->confine_tools);
            break;
        case PROP_EXCLUSIVE_MCP_CONFIG:
            g_value_set_string(value, priv->exclusive_mcp);
            break;
        case PROP_ACCESS_MODE:
            g_value_set_enum(value, priv->access_mode);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

/*
 * The one place an id enters the client, whoever says it: the host, or the
 * CLI's own output.  Every argv builder reads it from here.
 */
static void
cli_client_take_session_id(
    AiCliClient *self,
    const gchar *session_id
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    gchar *taken = NULL;

    if (session_id != NULL && session_id[0] != '\0')
    {
        if (AI_CLI_CLIENT_GET_CLASS(self)->session_id_is_text
                ? ai_cli_session_id_is_text(session_id)
                : ai_cli_session_id_is_valid(session_id))
            taken = g_strdup(session_id);
        else
            g_warning("%s: a session id that is not one was dropped; the "
                      "conversation starts fresh", G_OBJECT_TYPE_NAME(self));
    }
    g_free(priv->session_id);
    priv->session_id = taken;
}

static void
ai_cli_client_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    switch (prop_id)
    {
        case PROP_CONFIG:
            g_clear_object(&priv->config);
            priv->config = g_value_dup_object(value);
            break;
        case PROP_MODEL:
            g_clear_pointer(&priv->model, g_free);
            priv->model = g_value_dup_string(value);
            break;
        case PROP_MAX_TOKENS:
            priv->max_tokens = g_value_get_int(value);
            break;
        case PROP_SYSTEM_PROMPT:
            g_clear_pointer(&priv->system_prompt, g_free);
            priv->system_prompt = g_value_dup_string(value);
            break;
        case PROP_EXECUTABLE_PATH:
            g_clear_pointer(&priv->executable_path, g_free);
            priv->executable_path = g_value_dup_string(value);
            break;
        case PROP_SESSION_ID:
            cli_client_take_session_id(self, g_value_get_string(value));
            break;
        case PROP_SESSION_PERSISTENCE:
            priv->session_persistence = g_value_get_boolean(value);
            break;
        case PROP_WORKING_DIRECTORY:
            g_clear_pointer(&priv->working_directory, g_free);
            priv->working_directory = g_value_dup_string(value);
            break;
        case PROP_EFFORT_LEVEL:
            g_clear_pointer(&priv->effort_level, g_free);
            priv->effort_level = g_value_dup_string(value);
            break;
        case PROP_PROCESS_TIMEOUT_MS:
            priv->process_timeout_ms = g_value_get_int(value);
            break;
        case PROP_ENVIRONMENT:
            ai_cli_client_set_environment(AI_CLI_CLIENT(object),
                                          g_value_get_boxed(value));
            break;
        case PROP_BASE_ENVIRON:
        {
            g_autoptr(GError) refused = NULL;

            if (!ai_cli_client_set_base_environ(self,
                    g_value_get_boxed(value), &refused))
                g_message("ai-cli: %s", refused->message);
            break;
        }
        case PROP_BACKGROUND_WAIT_MS:
            priv->background_wait_ms = g_value_get_int(value);
            break;
        case PROP_FORK_SESSION:
            /* The setter, so a NONE class refuses the same way here. */
            ai_cli_client_set_fork_session(AI_CLI_CLIENT(object),
                                           g_value_get_boolean(value));
            break;
        case PROP_TURN_SUFFIX:
            ai_cli_client_set_turn_suffix(AI_CLI_CLIENT(object),
                                          g_value_get_string(value));
            break;
        case PROP_TOOLS_DISABLED:
            ai_cli_client_set_tools_disabled(AI_CLI_CLIENT(object),
                                             g_value_get_boolean(value));
            break;
        case PROP_CONFINE_TOOLS:
            ai_cli_client_set_confine_tools(AI_CLI_CLIENT(object),
                                            g_value_get_boolean(value));
            break;
        case PROP_EXCLUSIVE_MCP_CONFIG:
            ai_cli_client_set_exclusive_mcp_config(self,
                                                   g_value_get_string(value));
            break;
        case PROP_ACCESS_MODE:
        {
            g_autofree gchar *reason = NULL;

            ai_cli_client_set_access_mode(self, g_value_get_enum(value),
                                          &reason);
            if (reason != NULL)
                g_message("ai-cli: %s", reason);
            break;
        }
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_cli_client_constructed(GObject *object)
{
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    G_OBJECT_CLASS(ai_cli_client_parent_class)->constructed(object);

    /* Create config if not provided */
    if (priv->config == NULL)
    {
        priv->config = ai_config_new();
    }
}

static void ai_cli_client_notify(GObject *object, GParamSpec *pspec);

static void
ai_cli_client_class_init(AiCliClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = ai_cli_client_dispose;
    object_class->finalize = ai_cli_client_finalize;
    object_class->get_property = ai_cli_client_get_property;
    object_class->set_property = ai_cli_client_set_property;
    object_class->constructed = ai_cli_client_constructed;
    object_class->notify = ai_cli_client_notify;

    /* Virtual methods default to NULL - subclasses must implement */
    klass->get_executable_path = NULL;
    klass->build_argv = NULL;
    klass->parse_json_output = NULL;
    klass->parse_stream_line = NULL;
    klass->build_stdin = NULL;
    klass->chat_sync = NULL;

    /*
     * These two do have defaults. parse_stream_events falls back to
     * parse_stream_line so an unmigrated subclass keeps working, and spawn
     * handles the working directory every wrapper needs.
     */
    klass->parse_stream_events = ai_cli_client_real_parse_stream_events;
    klass->spawn = ai_cli_client_real_spawn;

    /**
     * AiCliClient:config:
     *
     * The configuration for this client.
     */
    properties[PROP_CONFIG] =
        g_param_spec_object("config",
                            "Config",
                            "The configuration for this client",
                            AI_TYPE_CONFIG,
                            G_PARAM_READWRITE | G_PARAM_CONSTRUCT |
                            G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:model:
     *
     * The model to use for requests.
     */
    properties[PROP_MODEL] =
        g_param_spec_string("model",
                            "Model",
                            "The model to use for requests",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:max-tokens:
     *
     * The default maximum tokens to generate.
     */
    properties[PROP_MAX_TOKENS] =
        g_param_spec_int("max-tokens",
                         "Max Tokens",
                         "The default maximum tokens to generate",
                         1, G_MAXINT, 4096,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:system-prompt:
     *
     * The default system prompt.
     */
    properties[PROP_SYSTEM_PROMPT] =
        g_param_spec_string("system-prompt",
                            "System Prompt",
                            "The default system prompt",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:executable-path:
     *
     * Override path to the CLI executable.
     */
    properties[PROP_EXECUTABLE_PATH] =
        g_param_spec_string("executable-path",
                            "Executable Path",
                            "Override path to the CLI executable",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:session-id:
     *
     * Current session ID for conversation continuity.
     */
    properties[PROP_SESSION_ID] =
        g_param_spec_string("session-id",
                            "Session ID",
                            "Current session ID for conversation continuity",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:session-persistence:
     *
     * Whether to persist sessions for conversation continuity.
     */
    properties[PROP_SESSION_PERSISTENCE] =
        g_param_spec_boolean("session-persistence",
                             "Session Persistence",
                             "Whether to persist sessions",
                             TRUE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:working-directory:
     *
     * The working directory for the CLI subprocess.
     */
    properties[PROP_WORKING_DIRECTORY] =
        g_param_spec_string("working-directory",
                            "Working Directory",
                            "The working directory for the CLI subprocess",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:effort-level:
     *
     * The reasoning effort level for the CLI provider.
     * Maps to --effort for Claude Code and --variant for OpenCode.
     * Accepts: "low", "medium", "high", "max". Defaults to "medium".
     */
    properties[PROP_EFFORT_LEVEL] =
        g_param_spec_string("effort-level",
                            "Effort Level",
                            "Reasoning effort level (low/medium/high/xhigh/max)",
                            "medium",
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:process-timeout-ms:
     *
     * Wall-clock deadline for one synchronous or shared streaming CLI subprocess run.
     * On expiry the child is killed and the call fails with
     * %AI_ERROR_TIMEOUT.  The default is 0, which disables the deadline:
     * a turn that runs for hours is still working.  Set a positive value
     * to bound a wedged child.  A #GCancellable still stops the run.
     *
     * Since: 0.23.3
     */
    /**
     * AiCliClient:environment:
     *
     * Variables to set for the CLI subprocess.
     *
     * Kept apart from an #AiAgentEndpoint's own environment so that
     * revoking an endpoint cannot strip a variable the caller set; the
     * two are merged at spawn, endpoint last.
     *
     * Since: 0.24.0
     */
    properties[PROP_ENVIRONMENT] =
        g_param_spec_boxed("environment",
                           "Environment",
                           "Variables to set for the CLI subprocess",
                           G_TYPE_HASH_TABLE,
                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:base-environ:
     *
     * The whole environment a CLI starts from, as `NAME=value` strings,
     * or %NULL to inherit this process's.  #AiCliClient:environment and a
     * tool endpoint's variables go on top.
     *
     * A client whose CLI is not a child of this process (claude-tmux)
     * refuses one.  A property setter has nowhere to put a #GError, so
     * the refusal is logged and the value stays %NULL;
     * ai_cli_client_set_base_environ() reports it.
     *
     * Since: 0.31.4
     */
    properties[PROP_BASE_ENVIRON] =
        g_param_spec_boxed("base-environ",
                           "Base Environment",
                           "The whole environment the CLI starts from",
                           G_TYPE_STRV,
                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:tool-endpoint:
     *
     * The #AiAgentEndpoint in force, or %NULL.
     *
     * Read-only on purpose: applying can fail -- an unsupported kind, a
     * temporary directory that could not be created -- and a property
     * setter has nowhere to put a #GError.  Use
     * ai_tool_endpoint_consumer_apply(); `notify::tool-endpoint` is the
     * change signal, which is why no bespoke signal exists for this.
     *
     * Since: 0.24.0
     */
    properties[PROP_TOOL_ENDPOINT] =
        g_param_spec_boxed("tool-endpoint",
                           "Tool Endpoint",
                           "Where this client's extra tools live",
                           AI_TYPE_AGENT_ENDPOINT,
                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    properties[PROP_PROCESS_TIMEOUT_MS] =
        g_param_spec_int("process-timeout-ms",
                         "Process Timeout (ms)",
                         "Wall-clock deadline for one CLI subprocess "
                         "run (0 disables)",
                         0, G_MAXINT, 0,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:background-wait-ms:
     *
     * How long a streamed run keeps reading after the CLI ended a turn
     * with background work of its own still open.
     *
     * Claude Code can end a turn -- write its `result` -- while a
     * sub-agent or a background shell it started is still running.  It
     * does not exit then: it waits for that work, and when it finishes
     * runs another turn by itself, with no new prompt, and writes a
     * second `result`.  The run reads on through that later turn, so its
     * text reaches the caller; this bounds the wait.  On expiry the CLI
     * is stopped, the run ends with what it has and a note naming the
     * work left open, and %AI_EVENT_BACKGROUND_ABANDONED is emitted.
     *
     * 0 waits for as long as the CLI keeps running (then only
     * #AiCliClient:process-timeout-ms bounds the run).  The default is
     * %AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS.  Only parsers that
     * report open background work arm it; today that is Claude Code's.
     * Grok Build is told the limit instead and keeps it itself; the run
     * ends the same way.
     *
     * Since: 0.16.1
     */
    properties[PROP_BACKGROUND_WAIT_MS] =
        g_param_spec_int("background-wait-ms",
                         "Background Wait (ms)",
                         "How long to wait for background work the CLI "
                         "left open at the end of a turn (0 waits as long "
                         "as the CLI runs)",
                         0, G_MAXINT,
                         AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS,
                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCliClient:fork-session:
     *
     * Whether the next turn resumes the session as a copy -- a new
     * session holding all of the original -- instead of extending it.
     *
     * One-shot: a turn that succeeds clears it (and notifies), and by
     * then #AiCliClient:session-id is the new session's id, as the CLI
     * reported it.  A turn that fails leaves both as they were, so the
     * same fork can be tried again.  It is only honoured when the turn
     * has a session to resume; a fresh turn with it set starts a new
     * session, which is what a fork would have given, and clears it too.
     *
     * Refused on a class whose #AiCliClientClass.fork_support is
     * %AI_CLI_FORK_SUPPORT_NONE: setting it %TRUE there logs a warning
     * and it stays %FALSE.  See ai_cli_client_supports_fork().
     *
     * #AiClaudeCodeClient and #AiOpenCodeClient each had a property of
     * this name before 0.17.0; it moved here, and setting it by name
     * works as it did.
     *
     * Since: 0.17.0
     */
    properties[PROP_FORK_SESSION] =
        g_param_spec_boolean("fork-session",
                             "Fork Session",
                             "Resume the session as a copy on the next "
                             "turn, once",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                             G_PARAM_EXPLICIT_NOTIFY);

    /**
     * AiCliClient:turn-suffix:
     *
     * The text appended to every turn's prompt.  %NULL (the default)
     * means %AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX, so a caller that never
     * sets it sends exactly what earlier versions sent.  An empty
     * string appends nothing.  Any other string is appended in place of
     * the default, verbatim: include the leading newlines yourself.
     *
     * A host sets this per turn, for example to tell the model that a
     * reply of only an emoji is fine in a chat that shows reactions.
     *
     * Since: 0.17.1
     */
    properties[PROP_TURN_SUFFIX] =
        g_param_spec_string("turn-suffix",
                            "Turn Suffix",
                            "Text appended to each turn's prompt "
                            "(NULL: the default instruction; empty: none)",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                            G_PARAM_EXPLICIT_NOTIFY);

    /**
     * AiCliClient:tools-disabled:
     *
     * Run the agent with no tools at all: no shell, no file access, no MCP
     * servers -- a plain text-in, text-out model.  A host that feeds the
     * agent untrusted text (chat messages, web pages) sets this so a
     * prompt injection cannot make the agent act on the machine.
     *
     * Only a class that can guarantee it honours this
     * (ai_cli_client_can_disable_tools()) runs with it set; any other
     * refuses to start the CLI at all, with %AI_ERROR_INVALID_REQUEST,
     * rather than start it with its tools.
     *
     * Since: 0.19.0
     */
    properties[PROP_TOOLS_DISABLED] =
        g_param_spec_boolean("tools-disabled",
                             "Tools Disabled",
                             "Run the CLI with no tools, or refuse to run it",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                             G_PARAM_EXPLICIT_NOTIFY);

    /**
     * AiCliClient:confine-tools:
     *
     * Take away the CLI's own tools that act on this machine -- its
     * shell, its file readers and writers, its subagents and its web
     * fetch -- while leaving the MCP servers the host configured for
     * the session.  A host that gives the agent a computer of its own
     * (a container, a VM) and serves file and shell tools that run
     * there sets this, so the agent's work happens in that computer and
     * not on the machine the CLI runs on.
     *
     * Unlike #AiCliClient:tools-disabled the model keeps tools: the MCP
     * servers its host named, in #AiCliClient:exclusive-mcp-config and in
     * the client's own endpoint or MCP config.  Every other MCP source is
     * dropped, and so is every setting, hook, skill, command and agent the
     * working directory holds: the agent writes that directory from its
     * computer, and the CLI would run what it finds there on this machine.
     * Each class maps the switch to its CLI's own static flags;
     * docs/confine-tools.org lists them.
     *
     * Only a class that can guarantee it honours this
     * (ai_cli_client_can_confine_tools()) runs with it set; any other
     * refuses to start the CLI at all, with %AI_ERROR_INVALID_REQUEST
     * and the reason from ai_cli_client_get_confine_tools_refusal(),
     * rather than start it with its tools.  With tools-disabled also
     * set, tools-disabled wins: no tools at all is stricter.
     *
     * Since: 0.23.0
     */
    properties[PROP_CONFINE_TOOLS] =
        g_param_spec_boolean("confine-tools",
                             "Confine Tools",
                             "Run the CLI without its own host shell and "
                             "file tools, or refuse to run it",
                             FALSE,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                             G_PARAM_EXPLICIT_NOTIFY);

    /**
     * AiCliClient:exclusive-mcp-config:
     *
     * The absolute path of a `{"mcpServers": {...}}` file that is the
     * CLI's only MCP configuration, or %NULL.
     *
     * With it set the CLI's own sources are left out: the working
     * directory's (`.mcp.json`, `.grok/config.toml`, `opencode.json`, a
     * trusted project's `.codex/config.toml`) and the user's.  Claude Code
     * and claude-tmux read the file themselves; for every other CLI the
     * host translates it with ai_mcp_config_endpoint_for() and applies the
     * endpoint, and this property is what makes that endpoint the only
     * one.  An endpoint or MCP config the host set on the client is still
     * used: this is about files the CLI finds by itself.
     *
     * Cursor, Antigravity and ACP agents have no switch that leaves their
     * own configuration out, so there only the host's half is kept.  A
     * path that is not absolute refuses every run.  See
     * docs/confine-tools.org.
     *
     * Since: 0.28.0
     */
    properties[PROP_EXCLUSIVE_MCP_CONFIG] =
        g_param_spec_string("exclusive-mcp-config",
                            "Exclusive MCP Config",
                            "The only MCP configuration file the CLI may use",
                            NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                            G_PARAM_EXPLICIT_NOTIFY);

    /**
     * AiCliClient:access-mode:
     *
     * How much the agent may do without asking, in the one vocabulary
     * every provider shares.  Setting it writes the provider's own
     * settings (skip-permissions, and permission-mode, mode, agent or
     * sandbox); setting one of those afterwards puts this back to
     * %AI_PERMISSION_MODE_DEFAULT, because it no longer says what is in
     * force.  A mode the CLI does not enforce becomes
     * %AI_PERMISSION_MODE_SUPERVISED, or changes nothing when it does not
     * enforce that either: use ai_cli_client_set_access_mode() to be told.
     *
     * It is not called permission-mode because claude-code, claude-tmux
     * and grok-build already have a property of that name, with the CLI's
     * own words in it.
     *
     * Since: 0.33.0
     */
    properties[PROP_ACCESS_MODE] =
        g_param_spec_enum("access-mode",
                          "Access Mode",
                          "How much the agent may do without asking",
                          AI_TYPE_PERMISSION_MODE,
                          AI_PERMISSION_MODE_DEFAULT,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                          G_PARAM_EXPLICIT_NOTIFY);

    g_object_class_install_properties(object_class, N_PROPS, properties);

    /**
     * AiCliClient::delta:
     * @self: the #AiCliClient
     * @text: the new text content
     *
     * Emitted when new text content is available during streaming.
     */
    signals[SIGNAL_DELTA] =
        g_signal_new("delta",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL,
                     NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * AiCliClient::stream-start:
     * @self: the #AiCliClient
     *
     * Emitted when streaming begins.
     */
    signals[SIGNAL_STREAM_START] =
        g_signal_new("stream-start",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL,
                     NULL,
                     G_TYPE_NONE, 0);

    /**
     * AiCliClient::stream-end:
     * @self: the #AiCliClient
     * @response: the final #AiResponse
     *
     * Emitted when streaming ends.
     */
    signals[SIGNAL_STREAM_END] =
        g_signal_new("stream-end",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL,
                     NULL,
                     G_TYPE_NONE, 1, AI_TYPE_RESPONSE);

    /**
     * AiCliClient::tool-use:
     * @self: the #AiCliClient
     * @tool_use: the #AiToolUse
     *
     * Emitted when a tool use is detected during streaming.
     */
    signals[SIGNAL_TOOL_USE] =
        g_signal_new("tool-use",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL,
                     NULL,
                     G_TYPE_NONE, 1, AI_TYPE_TOOL_USE);
}

static void
ai_cli_client_init(AiCliClient *self)
{
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    priv->config = NULL;
    priv->model = NULL;
    priv->system_prompt = NULL;
    priv->executable_path = NULL;
    priv->session_id = NULL;
    priv->max_tokens = 4096;
    priv->process_timeout_ms = 0;
    priv->background_wait_ms = AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS;
    priv->session_persistence = TRUE;
    priv->working_directory = NULL;
    priv->effort_level = g_strdup("medium");
    priv->cgroup_procs = NULL;
    priv->children = g_ptr_array_new_with_free_func(g_object_unref);
    g_mutex_init(&priv->children_lock);
}

/**
 * ai_cli_client_format_exit_error:
 *
 * See header for documentation.
 */
gchar *
ai_cli_client_format_exit_error(
    gint         exit_status,
    const gchar *stderr_data,
    const gchar *stdout_data
){
    const gchar *detail;

    /* Prefer stderr — that is where CLIs conventionally write errors.
     * But some CLIs exit non-zero with empty stderr and an error
     * message on stdout (notably anything that prints usage-on-error
     * or a JSON error envelope).  A previous version of this code
     * only checked for stderr being non-NULL, which produced the
     * unhelpful message "CLI exited with status N: " when stderr was
     * an empty string.  The empty-string check below is the fix. */
    if (stderr_data != NULL && stderr_data[0] != '\0')
    {
        detail = stderr_data;
    }
    else if (stdout_data != NULL && stdout_data[0] != '\0')
    {
        detail = stdout_data;
    }
    else
    {
        detail = "(no output on stderr or stdout)";
    }

    {
        g_autofree gchar *tail = ai_subprocess_utf8_tail(detail, -1,
                                    AI_SUBPROCESS_STDERR_TAIL_MAX);

        return g_strdup_printf("CLI exited with status %d: %s",
                               exit_status, tail);
    }
}

/*
 * ai_cli_client_describe_exit:
 * @subprocess: a #GSubprocess that has been waited for
 * @stderr_data: (nullable): what it wrote on stderr
 * @stdout_data: (nullable): what it wrote on stdout, used only when
 *   stderr is empty; pass %NULL when stdout is already accounted for
 *
 * Describes how @subprocess failed, for the end of an error message:
 * "exit 3; stderr: <text>", "signal 9", "exit 1; stdout: <text>".  The
 * text is the last %AI_SUBPROCESS_STDERR_TAIL_MAX bytes, cut on a
 * character boundary, with surrounding whitespace stripped.
 *
 * Returns: (transfer full) (nullable): the description, or %NULL when
 *   the process succeeded -- a zero exit is not a failure to describe
 */
gchar *
ai_cli_client_describe_exit(
	GSubprocess *subprocess,
	const gchar *stderr_data,
	const gchar *stdout_data
){
	g_autofree gchar *status = NULL;
	g_autofree gchar *tail = NULL;
	const gchar *stream;
	const gchar *text;

	g_return_val_if_fail(G_IS_SUBPROCESS(subprocess), NULL);

	/* A signal is not an exit status: asking for one is a critical. */
	if (g_subprocess_get_if_signaled(subprocess))
		status = g_strdup_printf("signal %d",
		                         g_subprocess_get_term_sig(subprocess));
	else if (g_subprocess_get_if_exited(subprocess) &&
	         g_subprocess_get_exit_status(subprocess) != 0)
		status = g_strdup_printf("exit %d",
		                         g_subprocess_get_exit_status(subprocess));
	else
		return NULL;

	/* Prefer stderr, where CLIs explain themselves; else stdout. */
	stream = "stderr";
	text   = stderr_data;
	if (text == NULL || text[0] == '\0')
	{
		stream = "stdout";
		text   = stdout_data;
	}

	if (text != NULL)
	{
		tail = ai_subprocess_utf8_tail(text, -1,
		                               AI_SUBPROCESS_STDERR_TAIL_MAX);
		g_strstrip(tail);
	}

	if (tail == NULL || tail[0] == '\0')
		return g_steal_pointer(&status);

	return g_strdup_printf("%s; %s: %s", status, stream, tail);
}

/*
 * ai_cli_client_append_exit_detail:
 * @error: (nullable): the error a failed run is reported with
 * @subprocess: the #GSubprocess, waited for
 * @stderr_data: (nullable): what it wrote on stderr
 *
 * Appends " (exit N; stderr: ...)" to @error's message when @subprocess
 * failed.  For an error built from what the CLI printed on stdout -- its
 * own error object -- this adds what only the exit and stderr know.
 * Does nothing on a zero exit or a %NULL @error.
 */
void
ai_cli_client_append_exit_detail(
	GError      *error,
	GSubprocess *subprocess,
	const gchar *stderr_data
){
	g_autofree gchar *detail = NULL;
	gchar *message;

	if (error == NULL)
		return;

	detail = ai_cli_client_describe_exit(subprocess, stderr_data, NULL);
	if (detail == NULL)
		return;

	message = g_strdup_printf("%s (%s)", error->message, detail);
	g_free(error->message);
	error->message = message;
}

/*
 * ai_cli_client_new_exit_error:
 * @subprocess: the failed #GSubprocess, waited for
 * @code: the #AiError code
 * @stderr_data: (nullable): what it wrote on stderr
 * @stdout_data: (nullable): what it wrote on stdout, the fallback
 *
 * The error for a CLI that failed without a message of its own on
 * stdout: "CLI failed (exit 3; stderr: <tail>)".
 *
 * Returns: (transfer full): a new #GError in %AI_ERROR
 */
GError *
ai_cli_client_new_exit_error(
	GSubprocess *subprocess,
	gint         code,
	const gchar *stderr_data,
	const gchar *stdout_data
){
	g_autofree gchar *detail = NULL;

	detail = ai_cli_client_describe_exit(subprocess, stderr_data,
	                                     stdout_data);
	if (detail == NULL)
		return g_error_new_literal(AI_ERROR, code, "CLI failed");

	return g_error_new(AI_ERROR, code, "CLI failed (%s)", detail);
}

/* A sum of two token counts; -1 is unknown, and so is a sum with one. */
static gint
cli_add_tokens(gint a, gint b)
{
    if (a < 0 || b < 0)
        return -1;

    return a > G_MAXINT - b ? G_MAXINT : a + b;
}

void
ai_cli_response_add_usage(
    AiResponse    *response,
    const AiUsage *usage
){
    AiUsage *before = ai_response_get_usage(response);
    g_autoptr(AiUsage) total = NULL;

    if (usage == NULL)
        return;

    if (before == NULL)
    {
        ai_response_set_usage(response, (AiUsage *)usage);
        return;
    }

    total = ai_usage_new(
        cli_add_tokens(MAX(ai_usage_get_input_tokens(before), 0),
                       MAX(ai_usage_get_input_tokens(usage), 0)),
        cli_add_tokens(MAX(ai_usage_get_output_tokens(before), 0),
                       MAX(ai_usage_get_output_tokens(usage), 0)));
    ai_usage_set_cache_tokens(total,
        cli_add_tokens(ai_usage_get_cache_read_tokens(before),
                       ai_usage_get_cache_read_tokens(usage)),
        cli_add_tokens(ai_usage_get_cache_write_tokens(before),
                       ai_usage_get_cache_write_tokens(usage)));
    /* What the context holds is the later one's to say, not a sum. */
    ai_usage_set_context(total,
        ai_usage_get_context_tokens(usage) >= 0
            ? ai_usage_get_context_tokens(usage)
            : ai_usage_get_context_tokens(before),
        ai_usage_get_context_window(usage) > 0
            ? ai_usage_get_context_window(usage)
            : ai_usage_get_context_window(before));
    ai_response_set_usage(response, total);
}

void
ai_cli_response_add_first_run(
    AiResponse *response,
    AiResponse *first
){
    gint64 first_cost = ai_response_get_cost_micros(first);
    gint64 second_cost = ai_response_get_cost_micros(response);

    ai_cli_response_add_usage(response, ai_response_get_usage(first));

    if (first_cost >= 0 && second_cost >= 0)
        ai_response_set_cost_micros(response,
            first_cost > G_MAXINT64 - second_cost
            ? G_MAXINT64 : first_cost + second_cost);
    else
        ai_response_set_cost_micros(response, -1);
}

AiResponse *
ai_cli_response_with_summary(
    AiResponse  *first,
    const gchar *summary
){
    g_autoptr(AiTextContent) text = ai_text_content_new(summary);

    ai_response_add_content_block(first,
        (AiContentBlock *)g_steal_pointer(&text));
    ai_response_set_stop_reason(first, AI_STOP_REASON_END_TURN);

    return g_object_ref(first);
}

#define AI_CLI_ERROR_LINE_MAX 512

/*
 * The string entries of @obj's "errors" array joined with "; ", or NULL
 * when there are none.
 */
static gchar *
cli_join_errors(JsonObject *obj)
{
    JsonArray *errors;
    g_autoptr(GString) joined = NULL;
    guint i;

    errors = ai_json_get_array(obj, "errors");
    if (errors == NULL)
        return NULL;

    joined = g_string_new(NULL);
    for (i = 0; i < json_array_get_length(errors); i++)
    {
        const gchar *entry = ai_json_array_get_string(errors, i, NULL);

        if (entry == NULL || entry[0] == '\0')
            continue;
        if (joined->len > 0)
            g_string_append(joined, "; ");
        g_string_append(joined, entry);
    }

    if (joined->len == 0)
        return NULL;
    return g_string_free(g_steal_pointer(&joined), FALSE);
}

/*
 * A copy of @text, cut to AI_CLI_ERROR_LINE_MAX bytes on a character
 * boundary and marked "..." when it was longer.
 */
static gchar *
cli_error_cut(const gchar *text)
{
    g_autofree gchar *head = NULL;
    const gchar *end;

    if (strlen(text) <= AI_CLI_ERROR_LINE_MAX)
        return g_strdup(text);

    g_utf8_validate(text, AI_CLI_ERROR_LINE_MAX, &end);
    head = g_strndup(text, end - text);
    return g_strconcat(head, "...", NULL);
}

/*
 * @obj serialized, cut by cli_error_cut().
 */
static gchar *
cli_error_line(JsonObject *obj)
{
    g_autoptr(JsonNode) node = NULL;
    g_autofree gchar *line = NULL;

    node = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(node, obj);
    line = json_to_string(node, FALSE);

    return cli_error_cut(line);
}

/*
 * The code an error line names, as text -- "permission-denied", or "403"
 * for a number -- from @obj's "code", else its "error" object's.  NULL
 * when there is none.
 */
static gchar *
cli_error_code(JsonObject *obj)
{
    JsonObject *nested;
    JsonNode *node;

    node = ai_json_member_of_type(obj, "code", JSON_NODE_VALUE);
    nested = ai_json_get_object(obj, "error");
    if (node == NULL && nested != NULL)
        node = ai_json_member_of_type(nested, "code", JSON_NODE_VALUE);
    if (node == NULL)
        return NULL;

    if (json_node_get_value_type(node) == G_TYPE_INT64)
        return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
    if (json_node_get_value_type(node) == G_TYPE_STRING &&
        json_node_get_string(node)[0] != '\0')
        return g_strdup(json_node_get_string(node));
    return NULL;
}

/*
 * ai_cli_client_cost_micros:
 *
 * See the private header for documentation.
 */
gint64
ai_cli_client_cost_micros(gdouble dollars)
{
    if (!isfinite(dollars) || dollars < 0.0)
        return -1;
    if (dollars >= (gdouble)G_MAXINT64 / 1000000.0)
        return G_MAXINT64;
    return (gint64)(dollars * 1000000.0);
}

/*
 * ai_cli_client_set_line_error:
 *
 * See the private header for documentation.
 */
void
ai_cli_client_set_line_error(
    JsonObject   *obj,
    const gchar  *reason,
    GError      **error
){
    g_autofree gchar *errors = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *code = NULL;
    g_autofree gchar *short_reason = NULL;
    g_autofree gchar *short_code = NULL;

    /* An API envelope passed through: {"error": {"code", "message"}}. */
    if (reason == NULL || reason[0] == '\0')
        reason = ai_json_get_string(ai_json_get_object(obj, "error"),
                                    "message", NULL);
    if (reason == NULL || reason[0] == '\0')
        reason = errors = cli_join_errors(obj);
    if (reason == NULL || reason[0] == '\0')
    {
        reason = ai_json_get_string(obj, "result", NULL);
        if (reason == NULL)
            reason = ai_json_get_string(obj, "text", NULL);
    }
    if (reason == NULL || reason[0] == '\0')
        reason = ai_json_get_string(obj, "subtype", NULL);
    if (reason != NULL && reason[0] != '\0')
    {
        /*
         * Both are the CLI's text, and a failed result line can carry
         * megabytes of model output: neither goes into the error whole.
         */
        short_reason = cli_error_cut(reason);

        /* A code goes in front, "permission-denied: ...", said once. */
        code = cli_error_code(obj);
        if (code != NULL && strstr(short_reason, code) == NULL)
        {
            short_code = cli_error_cut(code);
            g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
                        "CLI error: %s: %s", short_code, short_reason);
            return;
        }

        g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
                    "CLI error: %s", short_reason);
        return;
    }

    line = cli_error_line(obj);
    g_set_error(error, AI_ERROR, AI_ERROR_CLI_EXECUTION,
                "CLI error: Unknown error: %s", line);
}

/**
 * ai_cli_client_get_config:
 * @self: an #AiCliClient
 *
 * Gets the configuration for this client.
 *
 * Returns: (transfer none): the #AiConfig
 */
AiConfig *
ai_cli_client_get_config(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->config;
}

/**
 * ai_cli_client_get_model:
 * @self: an #AiCliClient
 *
 * Gets the model name.
 *
 * Returns: (transfer none) (nullable): the model name
 */
const gchar *
ai_cli_client_get_model(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->model;
}

/**
 * ai_cli_client_set_model:
 * @self: an #AiCliClient
 * @model: the model name
 *
 * Sets the model to use for requests.
 */
void
ai_cli_client_set_model(
    AiCliClient *self,
    const gchar *model
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->model, g_free);
    priv->model = g_strdup(model);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
}

/**
 * ai_cli_client_get_max_tokens:
 * @self: an #AiCliClient
 *
 * Gets the default max tokens setting.
 *
 * Returns: the max tokens
 */
gint
ai_cli_client_get_max_tokens(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), 4096);

    priv = ai_cli_client_get_instance_private(self);
    return priv->max_tokens;
}

/**
 * ai_cli_client_set_max_tokens:
 * @self: an #AiCliClient
 * @max_tokens: the max tokens
 *
 * Sets the default max tokens for requests.
 */
void
ai_cli_client_set_max_tokens(
    AiCliClient *self,
    gint         max_tokens
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->max_tokens = max_tokens;

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_TOKENS]);
}

/**
 * ai_cli_client_get_system_prompt:
 * @self: an #AiCliClient
 *
 * Gets the default system prompt.
 *
 * Returns: (transfer none) (nullable): the system prompt
 */
const gchar *
ai_cli_client_get_system_prompt(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->system_prompt;
}

/**
 * ai_cli_client_set_system_prompt:
 * @self: an #AiCliClient
 * @system_prompt: (nullable): the system prompt
 *
 * Sets the default system prompt for requests.
 */
void
ai_cli_client_set_system_prompt(
    AiCliClient *self,
    const gchar *system_prompt
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->system_prompt, g_free);
    priv->system_prompt = g_strdup(system_prompt);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SYSTEM_PROMPT]);
}

/**
 * ai_cli_client_get_executable_path:
 * @self: an #AiCliClient
 *
 * Gets the path to the CLI executable.
 *
 * Returns: (transfer none) (nullable): the executable path, or %NULL to search PATH
 */
const gchar *
ai_cli_client_get_executable_path(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->executable_path;
}

/**
 * ai_cli_client_set_executable_path:
 * @self: an #AiCliClient
 * @path: (nullable): the executable path, or %NULL to search PATH
 *
 * Sets the path to the CLI executable.
 */
void
ai_cli_client_set_executable_path(
    AiCliClient *self,
    const gchar *path
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->executable_path, g_free);
    priv->executable_path = g_strdup(path);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_EXECUTABLE_PATH]);
}

/**
 * ai_cli_session_id_is_valid:
 * @session_id: (nullable): a CLI's session id
 *
 * Whether @session_id can be a CLI's conversation id: 1 to
 * %AI_CLI_SESSION_ID_MAX characters of `[A-Za-z0-9_-]`, not starting with
 * `-`.  The id ends up in a command line and in file names, and a stored
 * one may have been written by somebody else.
 *
 * Returns: %TRUE when it is one
 */
gboolean
ai_cli_session_id_is_valid(const gchar *session_id)
{
    gsize i;

    if (session_id == NULL || session_id[0] == '\0' || session_id[0] == '-')
        return FALSE;
    for (i = 0; session_id[i] != '\0'; i++)
    {
        if (i >= AI_CLI_SESSION_ID_MAX)
            return FALSE;
        if (!g_ascii_isalnum(session_id[i]) && session_id[i] != '_' &&
            session_id[i] != '-')
            return FALSE;
    }
    return TRUE;
}

/**
 * ai_cli_session_id_is_text:
 * @session_id: (nullable): a session id
 *
 * Whether @session_id can be the id of an agent that is spoken to in JSON
 * and names its sessions as it likes (#AiAcpClient): UTF-8 text of 1 to
 * %AI_CLI_SESSION_ID_TEXT_MAX bytes with no control character.  Such an id
 * must not go in a command line or a file name;
 * ai_cli_session_id_is_valid() is the rule for one that does.
 *
 * Returns: %TRUE when it is one
 *
 * Since: 0.28.0
 */
gboolean
ai_cli_session_id_is_text(const gchar *session_id)
{
    const gchar *p;

    if (session_id == NULL || session_id[0] == '\0' ||
        strnlen(session_id, AI_CLI_SESSION_ID_TEXT_MAX + 1) >
            AI_CLI_SESSION_ID_TEXT_MAX ||
        !g_utf8_validate(session_id, -1, NULL))
        return FALSE;
    for (p = session_id; *p != '\0'; p = g_utf8_next_char(p))
    {
        if (g_unichar_iscntrl(g_utf8_get_char(p)))
            return FALSE;
    }
    return TRUE;
}

/**
 * ai_cli_client_get_session_id:
 * @self: an #AiCliClient
 *
 * Gets the current session ID for conversation continuity.
 *
 * Returns: (transfer none) (nullable): the session ID
 */
const gchar *
ai_cli_client_get_session_id(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->session_id;
}

/**
 * ai_cli_client_set_session_id:
 * @self: an #AiCliClient
 * @session_id: (nullable): the session ID
 *
 * Sets the session ID for conversation continuity.
 *
 * An id ai_cli_session_id_is_valid() refuses -- for #AiAcpClient, whose ids
 * travel as JSON, ai_cli_session_id_is_text() -- is dropped with a warning and
 * the client has no session: the next turn starts a new conversation.
 */
void
ai_cli_client_set_session_id(
    AiCliClient *self,
    const gchar *session_id
){
    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    cli_client_take_session_id(self, session_id);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SESSION_ID]);
}

/**
 * ai_cli_client_get_session_persistence:
 * @self: an #AiCliClient
 *
 * Gets whether session persistence is enabled.
 *
 * Returns: %TRUE if session persistence is enabled
 */
gboolean
ai_cli_client_get_session_persistence(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    priv = ai_cli_client_get_instance_private(self);
    return priv->session_persistence;
}

/**
 * ai_cli_client_get_splits_text_at_tool_use:
 * @self: an #AiCliClient
 *
 * Whether a tool call ends the text block being accumulated.
 *
 * Returns: %TRUE when this backend's streamed text is split at tool
 *   calls into one content block per segment
 */
gboolean
ai_cli_client_get_splits_text_at_tool_use(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    priv = ai_cli_client_get_instance_private(self);
    return priv->splits_text_at_tool_use;
}

/**
 * ai_cli_client_set_splits_text_at_tool_use:
 * @self: an #AiCliClient
 * @splits: whether a tool call closes the open text block
 *
 * Says that this backend writes one text block per segment, so a turn
 * that wrote a preamble, called tools and then wrote an answer produces
 * two content blocks rather than one holding both concatenated.
 *
 * Off by default, and opted into per backend rather than turned on for
 * everyone.  The accumulator's tail is only appended when no content
 * block exists yet -- which is what keeps a parser that assembles the
 * response from a final envelope, a "result" line say, from having the
 * deltas added a second time.  Splitting makes a block exist earlier, so
 * a backend that relies on that envelope would silently start reporting
 * whatever its deltas happened to contain instead.
 *
 * Before turning this on for a backend, check two things about it: that
 * its deltas carry the whole answer, and that anything its parser adds
 * from a final line is the same text rather than a substitute for it.
 */
void
ai_cli_client_set_splits_text_at_tool_use(
    AiCliClient *self,
    gboolean     splits
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->splits_text_at_tool_use = splits;
}

/**
 * ai_cli_client_set_session_persistence:
 * @self: an #AiCliClient
 * @persist: whether to persist sessions
 *
 * Sets whether to persist sessions for conversation continuity.
 */
void
ai_cli_client_set_session_persistence(
    AiCliClient *self,
    gboolean     persist
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->session_persistence = persist;

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_SESSION_PERSISTENCE]);
}

/**
 * ai_cli_client_get_working_directory:
 * @self: an #AiCliClient
 *
 * Gets the working directory for the CLI subprocess.
 *
 * Returns: (transfer none) (nullable): the working directory path
 */
const gchar *
ai_cli_client_get_working_directory(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->working_directory;
}

/**
 * ai_cli_client_set_working_directory:
 * @self: an #AiCliClient
 * @directory: (nullable): the working directory path, or %NULL to inherit
 *
 * Sets the working directory for the CLI subprocess. When set, the
 * subprocess will be spawned with this as its current working directory.
 * When %NULL, the subprocess inherits the parent process working directory.
 */
void
ai_cli_client_set_working_directory(
    AiCliClient *self,
    const gchar *directory
)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->working_directory, g_free);
    priv->working_directory = g_strdup(directory);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_WORKING_DIRECTORY]);
}

/**
 * ai_cli_client_get_effort_level:
 * @self: an #AiCliClient
 *
 * Gets the reasoning effort level.
 *
 * Returns: (transfer none) (nullable): the effort level string
 */
const gchar *
ai_cli_client_get_effort_level(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), "medium");

    priv = ai_cli_client_get_instance_private(self);
    return priv->effort_level;
}

/**
 * ai_cli_client_set_effort_level:
 * @self: an #AiCliClient
 * @effort_level: (nullable): the effort level
 *   (low/medium/high/xhigh/max), or %NULL to reset to default (medium)
 *
 * Sets the reasoning effort level. Maps to --effort for Claude Code
 * and Antigravity, --variant for OpenCode, and --reasoning-effort for
 * Grok Build.
 */
void
ai_cli_client_set_effort_level(
    AiCliClient *self,
    const gchar *effort_level
)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->effort_level, g_free);
    priv->effort_level = g_strdup(effort_level != NULL ? effort_level : "medium");

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_EFFORT_LEVEL]);
}

/**
 * ai_cli_client_get_turn_suffix:
 * @self: an #AiCliClient
 *
 * Gets the turn suffix as set.  %NULL means none was set, so the
 * default (%AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX) applies; use
 * ai_cli_client_get_effective_turn_suffix() for the text that is sent.
 *
 * Returns: (transfer none) (nullable): the suffix set, or %NULL
 *
 * Since: 0.17.1
 */
const gchar *
ai_cli_client_get_turn_suffix(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->turn_suffix;
}

/**
 * ai_cli_client_set_turn_suffix:
 * @self: an #AiCliClient
 * @turn_suffix: (nullable): the text to append to each turn's prompt,
 *   "" for none, or %NULL for %AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX
 *
 * Sets the text appended to every turn's prompt from the next turn on.
 * The text is appended verbatim, so a replacement that should stand
 * apart from the user's text starts with its own newlines.
 *
 * Since: 0.17.1
 */
void
ai_cli_client_set_turn_suffix(
    AiCliClient *self,
    const gchar *turn_suffix
)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);

    /* Unchanged: no notify, as G_PARAM_EXPLICIT_NOTIFY promises. */
    if (g_strcmp0(priv->turn_suffix, turn_suffix) == 0)
    {
        return;
    }

    g_clear_pointer(&priv->turn_suffix, g_free);
    priv->turn_suffix = g_strdup(turn_suffix);

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TURN_SUFFIX]);
}

/**
 * ai_cli_client_get_effective_turn_suffix:
 * @self: (nullable): an #AiCliClient, or %NULL for the default
 *
 * Gets the text a turn's prompt ends with: the #AiCliClient:turn-suffix
 * when set, otherwise %AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX.  It is "" when
 * the suffix was set empty.
 *
 * Returns: (transfer none) (not nullable): the suffix to append
 *
 * Since: 0.17.1
 */
const gchar *
ai_cli_client_get_effective_turn_suffix(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    /* No client (a static prompt builder): the default text. */
    if (self == NULL)
    {
        return AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX;
    }

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self),
                         AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX);

    priv = ai_cli_client_get_instance_private(self);
    return priv->turn_suffix != NULL ? priv->turn_suffix
                                     : AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX;
}

/**
 * ai_cli_client_append_turn_suffix:
 * @self: (nullable): an #AiCliClient, or %NULL for the default
 * @prompt: the prompt being built
 *
 * Appends the effective turn suffix to @prompt.  Every CLI provider
 * ends its prompt with this call, so one property governs all of them.
 *
 * Since: 0.17.1
 */
void
ai_cli_client_append_turn_suffix(
    AiCliClient *self,
    GString     *prompt
)
{
    g_return_if_fail(prompt != NULL);

    g_string_append(prompt, ai_cli_client_get_effective_turn_suffix(self));
}

/**
 * ai_cli_client_get_process_timeout_ms:
 * @self: an #AiCliClient
 *
 * Returns: the wall-clock deadline (in ms) applied to one synchronous or shared streaming
 *   CLI subprocess run, or 0 when disabled.  The default is 0.
 *
 * Since: 0.23.3
 */
gint
ai_cli_client_get_process_timeout_ms(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), 0);

    priv = ai_cli_client_get_instance_private(self);
    return priv->process_timeout_ms;
}

/**
 * ai_cli_client_set_process_timeout_ms:
 * @self: an #AiCliClient
 * @timeout_ms: deadline in milliseconds; 0 disables
 *
 * Bounds one synchronous or shared streaming CLI subprocess run.  On expiry the child is
 * killed and the call fails with %AI_ERROR_TIMEOUT.  Providers that
 * override chat_sync with their own orchestration (the tmux client)
 * bound their turns with their own knobs instead.
 *
 * Since: 0.23.3
 */
void
ai_cli_client_set_process_timeout_ms(
    AiCliClient *self,
    gint         timeout_ms
)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    g_return_if_fail(timeout_ms >= 0);

    priv = ai_cli_client_get_instance_private(self);
    priv->process_timeout_ms = timeout_ms;

    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_PROCESS_TIMEOUT_MS]);
}

/**
 * ai_cli_client_get_background_wait_ms:
 * @self: an #AiCliClient
 *
 * Returns: how long (in ms) a streamed run waits for background work the
 *   CLI left open at the end of a turn, or 0 for as long as the CLI runs.
 *   See #AiCliClient:background-wait-ms.
 *
 * Since: 0.16.1
 */
gint
ai_cli_client_get_background_wait_ms(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), 0);

    priv = ai_cli_client_get_instance_private(self);
    return priv->background_wait_ms;
}

/**
 * ai_cli_client_set_background_wait_ms:
 * @self: an #AiCliClient
 * @wait_ms: the bound in milliseconds; 0 waits as long as the CLI runs
 *
 * Bounds how long a streamed run keeps reading after the CLI ended a turn
 * with background work still open.  See #AiCliClient:background-wait-ms
 * for what happens when it expires.
 *
 * Since: 0.16.1
 */
void
ai_cli_client_set_background_wait_ms(
    AiCliClient *self,
    gint         wait_ms
)
{
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    g_return_if_fail(wait_ms >= 0);

    priv = ai_cli_client_get_instance_private(self);
    priv->background_wait_ms = wait_ms;

    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_BACKGROUND_WAIT_MS]);
}

/*
 * cli_executable_lookup:
 * @self: an #AiCliClient
 * @out_explicit: (out): the #AiCliClient:executable-path override, or %NULL
 * @out_name: (out): the subclass's executable name, when there is no override
 * @error: return location for a #GError
 *
 * The half of resolving the executable that reads the client: the
 * override, else the subclass's get_executable_path() (which may read the
 * model or the environment).  Touches no file, so it is what runs on the
 * caller's thread; cli_executable_check() does the rest anywhere.
 *
 * Returns: %FALSE when there is nothing to look for
 */
gboolean
ai_cli_client_executable_lookup(
    AiCliClient  *self,
    gchar       **out_explicit,
    gchar       **out_name,
    GError      **error
){
    AiCliClientClass *klass;
    AiCliClientPrivate *priv;

    klass = AI_CLI_CLIENT_GET_CLASS(self);
    priv = ai_cli_client_get_instance_private(self);
    *out_explicit = NULL;
    *out_name = NULL;

    /* Check explicit path override first */
    if (priv->executable_path != NULL && priv->executable_path[0] != '\0')
    {
        *out_explicit = g_strdup(priv->executable_path);
        return TRUE;
    }

    /* Ask subclass for executable path (may check env vars) */
    if (klass->get_executable_path != NULL)
    {
        *out_name = klass->get_executable_path(self);
    }

    if (*out_name == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
                    "CLI executable path not configured");
        return FALSE;
    }

    return TRUE;
}

/* Defined with the other test seams, below; read without a lock. */
static AiCliResolveHook cli_resolve_hook;
static gpointer         cli_resolve_hook_data;

/*
 * cli_executable_check:
 * @explicit_path: (nullable): the override from cli_executable_lookup()
 * @cli_path: (nullable): the name from cli_executable_lookup()
 * @cancellable: (nullable): cancelled before any file test, after the hook
 * @error: return location for a #GError
 *
 * The half of resolving the executable that touches the filesystem: an
 * executable test on an absolute path, or a search of PATH.  Reads only
 * its arguments, so it may run on any thread.
 *
 * Returns: (transfer full) (nullable): the resolved path
 */
gchar *
ai_cli_client_executable_check(
    const gchar  *explicit_path,
    const gchar  *cli_path,
    GCancellable *cancellable,
    GError      **error
){
    if (cli_resolve_hook != NULL)
        cli_resolve_hook(cancellable, cli_resolve_hook_data);

    /*
     * A cancel during the hook is a cancelled lookup: do not stat or
     * walk PATH, and do not hand back a path a caller could spawn.
     */
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;

    if (explicit_path != NULL)
    {
        if (g_file_test(explicit_path, G_FILE_TEST_IS_EXECUTABLE))
        {
            return g_strdup(explicit_path);
        }

        g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
                    "Specified CLI executable not found: %s",
                    explicit_path);
        return NULL;
    }

    /*
     * Lookup returns FALSE rather than a NULL name.  A caller that
     * still hands one in must not reach g_path_is_absolute(NULL).
     */
    if (cli_path == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
                    "CLI executable path not configured");
        return NULL;
    }

    /* If it's an absolute path, verify it exists */
    if (g_path_is_absolute(cli_path))
    {
        if (g_file_test(cli_path, G_FILE_TEST_IS_EXECUTABLE))
        {
            return g_strdup(cli_path);
        }

        g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
                    "CLI executable not found: %s", cli_path);
        return NULL;
    }

    /* Search PATH for the executable */
    {
        g_autofree gchar *found_path = g_find_program_in_path(cli_path);

        if (found_path != NULL)
        {
            return g_steal_pointer(&found_path);
        }
    }

    g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND,
                "CLI executable '%s' not found in PATH", cli_path);
    return NULL;
}

/**
 * ai_cli_client_resolve_executable:
 * @self: an #AiCliClient
 * @error: (out) (optional): return location for a #GError
 *
 * Resolves the CLI executable path. Uses the subclass virtual method
 * to get the executable name, then checks for environment variable
 * overrides before searching PATH.
 *
 * Returns: (transfer full) (nullable): the resolved path, or %NULL on error
 */
gchar *
ai_cli_client_resolve_executable(
    AiCliClient  *self,
    GError      **error
){
    g_autofree gchar *explicit_path = NULL;
    g_autofree gchar *cli_path = NULL;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    if (!ai_cli_client_executable_lookup(self, &explicit_path, &cli_path, error))
        return NULL;

    return ai_cli_client_executable_check(explicit_path, cli_path, NULL, error);
}

/*
 * Preparing a launch off the caller's thread (VENTURE #291)
 *
 * A CLI launch needs three things before the spawn: the argv, the stdin
 * text, and the executable's resolved path.  Two of those touch the
 * filesystem.  Resolving the executable stats files or walks PATH, and
 * some argv words are files a subclass writes there: Claude Code takes
 * its system prompt as --system-prompt-file (a prompt can outgrow one
 * argv word), Codex takes images only by path.  The asynchronous entry
 * points used to do all of it on the thread that called them, which in
 * libreclaw and clawtilla is the daemon's main loop.  A large prompt or
 * a slow disk then stalls every other session that loop serves.
 *
 * build_argv and build_stdin themselves cannot simply move to a worker.
 * They read the client's properties, which the caller may set from its
 * own thread at any moment and which take no lock, and several of them
 * write the client too: Claude Code records whether stdin is JSON for
 * build_stdin, Codex records the turn's prompt and its pending RPC,
 * Antigravity stashes the turn for build_stdin.  Running them on a
 * worker would race every setter.
 *
 * So the work is split where it is safe to split it:
 *
 *  1. On the caller's thread, ai_cli_client_prepare_launch_async() reads
 *     what the executable lookup needs and runs build_argv and
 *     build_stdin with a CliIoPlan installed for this thread.  A
 *     subclass that needs a file calls ai_cli_client_spill(), which
 *     sees the plan, records the file's contents and returns a
 *     placeholder word.  ai_cli_client_retire_path() likewise records
 *     the previous turn's files instead of unlinking them.
 *  2. On a worker, cli_prepare_thread() unlinks the retired files,
 *     resolves the executable, and writes every recorded file.  It reads
 *     only the plan, which nothing else can reach.
 *  3. Back on the caller's context (the GTask's), the finish function
 *     puts each path where its placeholder was in argv and hands it to
 *     the subclass's commit callback, then returns argv and stdin.  The
 *     caller spawns.
 *
 * The plan is found through a GPrivate, not the client, so a synchronous
 * run of the same client on another thread at the same moment writes
 * its files inline as it always did and never lands in this plan.
 *
 * Cancellation: the worker checks the cancellable before each file and
 * after the last; if it was cancelled, or a write failed, it removes
 * every file it wrote before it returns.  If the cancel arrives after
 * the worker finished, the finish function reports CANCELLED and the
 * plan's destructor hands the files to a background unlink.  Either way
 * a file reaches a subclass only through commit, and a file that never
 * reached one is removed.
 */

typedef struct
{
    gchar            *word;      /* the placeholder in argv */
    gchar            *tmpl;      /* g_file_open_tmp() template */
    GBytes           *contents;
    AiCliSpillCommit  commit;
    gpointer          user_data;
    gchar            *path;      /* written by the worker, or NULL */
    gboolean          committed; /* the subclass owns @path now */
} CliSpill;

typedef struct
{
    AiCliClient *client;         /* the client being built; not a ref */
    gchar       *word_prefix;    /* "@@ai-glib-spill-<uuid>-" */
    GPtrArray   *spills;         /* CliSpill */
    GPtrArray   *retired;        /* gchar *: unlink before writing */
} CliIoPlan;

typedef struct
{
    AiCliClient *client;         /* ref */
    gchar       *explicit_path;
    gchar       *cli_path;
    gchar      **argv;           /* NULL when build_argv refused */
    gchar       *stdin_data;
    CliIoPlan   *plan;
    gchar       *executable;     /* resolved by the worker */
    gchar       *process_key;    /* set by the finish function */
} CliLaunchPrep;

/* The plan build_argv is running under on this thread, if any. */
static GPrivate cli_io_plan_key;

static AiCliSpillHook cli_spill_hook;
static gpointer       cli_spill_hook_data;
static AiCliFsHook    cli_fs_hook;
static gpointer       cli_fs_hook_data;

#define CLI_SPILL_WORD_PREFIX "@@ai-glib-spill-"

/**
 * ai_cli_client_set_spill_hook: (skip)
 * @hook: (nullable): called after each spilled file is written
 * @user_data: passed to @hook
 *
 * Test seam, private.  Set it before any launch and clear it after:
 * it is read by worker threads without a lock.
 */
void
ai_cli_client_set_spill_hook(
    AiCliSpillHook hook,
    gpointer       user_data
){
    cli_spill_hook = hook;
    cli_spill_hook_data = user_data;
}

/**
 * ai_cli_client_set_resolve_hook: (skip)
 * @hook: (nullable): called before the filesystem half of a lookup
 * @user_data: passed to @hook
 *
 * Test seam, private.  See AiCliResolveHook.
 */
void
ai_cli_client_set_resolve_hook(
    AiCliResolveHook hook,
    gpointer         user_data
){
    cli_resolve_hook = hook;
    cli_resolve_hook_data = user_data;
}

/**
 * ai_cli_client_set_fs_hook: (skip)
 * @hook: (nullable): called before file I/O that is not a lookup
 * @user_data: passed to @hook
 *
 * Test seam, private.  See AiCliFsHook.
 */
void
ai_cli_client_set_fs_hook(
    AiCliFsHook hook,
    gpointer    user_data
){
    cli_fs_hook = hook;
    cli_fs_hook_data = user_data;
}

/*
 * ai_cli_client_invoke_fs_hook:
 * @cancellable: (nullable): the operation's cancellable
 *
 * Runs the fs hook, if one is set.  Callers are workers about to do
 * file I/O.
 */
void
ai_cli_client_invoke_fs_hook(GCancellable *cancellable)
{
    if (cli_fs_hook != NULL)
        cli_fs_hook(cancellable, cli_fs_hook_data);
}

static void
cli_spill_free(gpointer data)
{
    CliSpill *spill = data;

    g_free(spill->word);
    g_free(spill->tmpl);
    g_bytes_unref(spill->contents);
    g_free(spill->path);
    g_free(spill);
}

/* Worker: unlink every path in a list.  The task data is a GPtrArray. */
static void
cli_unlink_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    GPtrArray *paths = task_data;
    guint i;

    (void)source_object;

    /* The stall is on this worker.  A cancel does not keep the file. */
    ai_cli_client_invoke_fs_hook(cancellable);

    for (i = 0; i < paths->len; i++)
        (void)g_unlink(g_ptr_array_index(paths, i));

    g_task_return_boolean(task, TRUE);
}

/* Unlink @paths (taken) on a worker; nothing waits for it. */
static void
cli_unlink_paths_in_background(GPtrArray *paths)
{
    GTask *task;

    if (paths->len == 0)
    {
        g_ptr_array_unref(paths);
        return;
    }

    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_source_tag(task, cli_unlink_paths_in_background);
    g_task_set_task_data(task, paths, (GDestroyNotify)g_ptr_array_unref);
    g_task_run_in_thread(task, cli_unlink_thread);
    g_object_unref(task);
}

/*
 * ai_cli_unlink_in_background:
 * @path: a file to remove
 *
 * Removes @path on a worker.  For a subclass on the caller's thread --
 * a commit callback replacing a file a concurrent turn left in its slot
 * -- where an unlink of its own would be I/O on the main loop.
 */
void
ai_cli_unlink_in_background(const gchar *path)
{
    GPtrArray *paths;

    g_return_if_fail(path != NULL);

    paths = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(paths, g_strdup(path));
    cli_unlink_paths_in_background(paths);
}

static void
cli_io_plan_free(CliIoPlan *plan)
{
    GPtrArray *orphans;
    guint i;

    if (plan == NULL)
        return;

    /*
     * A file the worker wrote that no subclass took -- the launch was
     * cancelled after the worker had finished, or its result was never
     * read -- is removed, off whatever thread this is.
     */
    orphans = g_ptr_array_new_with_free_func(g_free);
    for (i = 0; i < plan->spills->len; i++)
    {
        CliSpill *spill = g_ptr_array_index(plan->spills, i);

        if (spill->path != NULL && !spill->committed)
            g_ptr_array_add(orphans, g_steal_pointer(&spill->path));
    }
    cli_unlink_paths_in_background(orphans);

    g_free(plan->word_prefix);
    g_ptr_array_unref(plan->spills);
    g_ptr_array_unref(plan->retired);
    g_free(plan);
}

static void
cli_launch_prep_free(gpointer data)
{
    CliLaunchPrep *prep = data;

    g_clear_object(&prep->client);
    g_free(prep->explicit_path);
    g_free(prep->cli_path);
    g_strfreev(prep->argv);
    g_free(prep->stdin_data);
    cli_io_plan_free(prep->plan);
    g_free(prep->executable);
    g_free(prep->process_key);
    g_free(prep);
}

/* The plan for @self on this thread, or NULL when spills are inline. */
static CliIoPlan *
cli_io_plan_for(AiCliClient *self)
{
    CliIoPlan *plan = g_private_get(&cli_io_plan_key);

    return plan != NULL && plan->client == self ? plan : NULL;
}

/*
 * cli_spill_write:
 * @tmpl: a g_file_open_tmp() template
 * @contents: what to write
 * @cancellable: (nullable): passed to the test hook
 * @error: return location for a #GError
 *
 * Writes @contents to a new private temporary file.  g_file_open_tmp()
 * creates with 0600 and O_EXCL: a system prompt is an agent's identity
 * and instructions, and it goes in a directory every user can list.
 * Written through that descriptor rather than with
 * g_file_set_contents(), which would write a second file and rename it
 * over one this function never chose the mode of.  Reads only its
 * arguments, so it runs on whichever thread is writing.
 *
 * Returns: (transfer full) (nullable): the new file's path
 */
static gchar *
cli_spill_write(
    const gchar   *tmpl,
    GBytes        *contents,
    GCancellable  *cancellable,
    GError       **error
){
    g_autofree gchar *path = NULL;
    const gchar *at;
    gsize remaining;
    gint fd;

    fd = g_file_open_tmp(tmpl, &path, error);
    if (fd < 0)
        return NULL;

    at = g_bytes_get_data(contents, &remaining);
    while (remaining > 0)
    {
        gssize written = write(fd, at, remaining);

        if (written < 0)
        {
            gint saved = errno;

            if (saved == EINTR)
                continue;

            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                        "could not write %s: %s", path, g_strerror(saved));
            (void)close(fd);
            (void)g_unlink(path);
            return NULL;
        }

        at += written;
        remaining -= (gsize)written;
    }

    if (close(fd) != 0)
    {
        gint saved = errno;

        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                    "could not close %s: %s", path, g_strerror(saved));
        (void)g_unlink(path);
        return NULL;
    }

    if (cli_spill_hook != NULL)
        cli_spill_hook(path, cancellable, cli_spill_hook_data);

    return g_steal_pointer(&path);
}

/**
 * ai_cli_client_spill: (skip)
 * @self: an #AiCliClient
 * @tmpl: a g_file_open_tmp() template; "XXXXXX" may be followed by a
 *   suffix such as ".png"
 * @contents: the file's contents
 * @commit: called with the written path, on the thread building argv
 * @user_data: passed to @commit
 * @error: return location for a #GError
 *
 * Asks for a private temporary file holding @contents, from inside
 * build_argv or build_stdin.  The returned word goes into argv where the
 * path belongs.  During an asynchronous launch it is a placeholder the
 * base replaces once a worker has written the file, and @commit runs
 * then; otherwise the file is written now, @commit runs before this
 * returns, and the word is the path.
 *
 * Returns: (transfer full) (nullable): the argv word, or %NULL with
 *   @error set when an inline write failed
 */
gchar *
ai_cli_client_spill(
    AiCliClient       *self,
    const gchar       *tmpl,
    GBytes            *contents,
    AiCliSpillCommit   commit,
    gpointer           user_data,
    GError           **error
){
    CliIoPlan *plan;
    CliSpill *spill;
    gchar *path;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(tmpl != NULL, NULL);
    g_return_val_if_fail(contents != NULL, NULL);
    g_return_val_if_fail(commit != NULL, NULL);

    plan = cli_io_plan_for(self);
    if (plan == NULL)
    {
        /* A synchronous launch: blocking already, so write it now. */
        path = cli_spill_write(tmpl, contents, NULL, error);
        if (path != NULL)
            commit(self, path, path, user_data);
        return path;
    }

    spill = g_new0(CliSpill, 1);
    spill->word = g_strdup_printf("%s%u@@", plan->word_prefix,
                                  plan->spills->len);
    spill->tmpl = g_strdup(tmpl);
    spill->contents = g_bytes_ref(contents);
    spill->commit = commit;
    spill->user_data = user_data;
    g_ptr_array_add(plan->spills, spill);

    return g_strdup(spill->word);
}

/**
 * ai_cli_client_retire_path: (skip)
 * @self: an #AiCliClient
 * @path: a file an earlier commit handed the subclass
 *
 * Removes a spilled file the subclass no longer needs.  During an
 * asynchronous launch the unlink is done by that launch's worker, first;
 * otherwise it is done now.  A placeholder word (a launch cancelled
 * before its commit) is not a file and is ignored.
 */
void
ai_cli_client_retire_path(
    AiCliClient *self,
    const gchar *path
){
    CliIoPlan *plan;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    if (path == NULL || ai_cli_client_is_spill_word(path))
        return;

    plan = cli_io_plan_for(self);
    if (plan != NULL)
        g_ptr_array_add(plan->retired, g_strdup(path));
    else
        (void)g_unlink(path);
}

/**
 * ai_cli_client_is_spill_word: (skip)
 * @word: (nullable): an argv word, or a path a subclass stored
 *
 * Returns: whether @word is a placeholder from ai_cli_client_spill()
 */
gboolean
ai_cli_client_is_spill_word(const gchar *word)
{
    return word != NULL && g_str_has_prefix(word, CLI_SPILL_WORD_PREFIX);
}

/* Remove every file the plan's worker wrote; used on failure. */
static void
cli_io_plan_remove_written(CliIoPlan *plan)
{
    guint i;

    for (i = 0; i < plan->spills->len; i++)
    {
        CliSpill *spill = g_ptr_array_index(plan->spills, i);

        if (spill->path != NULL)
        {
            (void)g_unlink(spill->path);
            g_clear_pointer(&spill->path, g_free);
        }
    }
}

/*
 * Worker: everything a launch needs from the filesystem.  Reads and
 * writes only @prep, which the caller's thread does not touch until the
 * task returns.
 */
static void
cli_prepare_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    CliLaunchPrep *prep = task_data;
    CliIoPlan *plan = prep->plan;
    GError *error = NULL;
    guint i;

    (void)source_object;

    /* The previous turn's files go even if this launch goes no further. */
    for (i = 0; i < plan->retired->len; i++)
        (void)g_unlink(g_ptr_array_index(plan->retired, i));

    if (prep->argv == NULL)
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Failed to build command line arguments");
        return;
    }

    prep->executable = ai_cli_client_executable_check(prep->explicit_path,
                                                     prep->cli_path,
                                                     cancellable, &error);
    if (prep->executable == NULL)
    {
        g_task_return_error(task, error);
        return;
    }

    for (i = 0; i < plan->spills->len; i++)
    {
        CliSpill *spill = g_ptr_array_index(plan->spills, i);

        if (g_cancellable_set_error_if_cancelled(cancellable, &error))
            break;

        spill->path = cli_spill_write(spill->tmpl, spill->contents,
                                      cancellable, &error);
        if (spill->path == NULL)
            break;
    }

    /* A cancel that came while the last file was written counts too. */
    if (error == NULL)
        (void)g_cancellable_set_error_if_cancelled(cancellable, &error);

    if (error != NULL)
    {
        cli_io_plan_remove_written(plan);
        g_task_return_error(task, error);
        return;
    }

    g_task_return_boolean(task, TRUE);
}

/* One field of a process key: its length, then its bytes. */
static void
process_key_add(GChecksum *sum, const gchar *text)
{
    g_autofree gchar *length = NULL;

    if (text == NULL)
        text = "";
    length = g_strdup_printf("%" G_GSIZE_FORMAT ":", strlen(text));
    g_checksum_update(sum, (const guchar *)length, -1);
    g_checksum_update(sum, (const guchar *)text, -1);
}

/* A table of variables, in a fixed order. */
static void
process_key_add_env(GChecksum *sum, GHashTable *env)
{
    g_autoptr(GList) names = NULL;
    GList *l;

    if (env != NULL)
        names = g_list_sort(g_hash_table_get_keys(env),
                            (GCompareFunc)g_strcmp0);
    for (l = names; l != NULL; l = l->next)
    {
        process_key_add(sum, l->data);
        process_key_add(sum, g_hash_table_lookup(env, l->data));
    }
    process_key_add(sum, NULL);
}

/* A whole environment.  An empty one is not the same as %NULL, which inherits. */
static void
process_key_add_base_environ(GChecksum *sum, GStrv envp)
{
    guint i;

    process_key_add(sum, envp != NULL ? "replaced" : "inherited");
    for (i = 0; envp != NULL && envp[i] != NULL; i++)
        process_key_add(sum, envp[i]);
    process_key_add(sum, NULL);
}

/*
 * cli_launch_process_key:
 *
 * What a CLI process is started with, less what says which conversation
 * to open: the executable, its arguments, the directory and the
 * environment.  A turn may run in a kept process only when this is what
 * that process was started with, so a changed model, effort, tool list or
 * credential starts a new one.
 *
 * A file the launch writes counts by its contents, since its name is new
 * every turn.  A digest, because the environment holds secrets and this
 * is kept for as long as the process is.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL when this client
 *   does not keep its process
 */
static gchar *
cli_launch_process_key(AiCliClient *self, CliLaunchPrep *prep)
{
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    g_autoptr(GChecksum) sum = NULL;
    guint i;
    guint j;

    if (priv->keep_skip == NULL)
        return NULL;

    sum = g_checksum_new(G_CHECKSUM_SHA256);
    process_key_add(sum, prep->executable);
    process_key_add(sum, priv->working_directory);
    process_key_add(sum, priv->keep_detail);

    for (i = 1; prep->argv[i] != NULL; i++)
    {
        const gchar *word = prep->argv[i];
        guint skip = priv->keep_skip(word);

        if (skip > 0)
        {
            while (--skip > 0 && prep->argv[i + 1] != NULL)
                i++;
            continue;
        }

        for (j = 0; j < prep->plan->spills->len; j++)
        {
            CliSpill *spill = g_ptr_array_index(prep->plan->spills, j);
            gconstpointer bytes;
            gsize size;

            if (g_strcmp0(word, spill->word) != 0)
                continue;

            bytes = g_bytes_get_data(spill->contents, &size);
            g_checksum_update(sum, bytes, (gssize)size);
            word = "";
            break;
        }
        process_key_add(sum, word);
    }

    process_key_add(sum, NULL);
    process_key_add_base_environ(sum, priv->base_environ);
    process_key_add_env(sum, priv->environment);
    process_key_add_env(sum, priv->tool_endpoint != NULL
                             ? priv->tool_endpoint->env : NULL);

    return g_strdup(g_checksum_get_string(sum));
}

/* What ai_cli_client_prepare_launch_async() hands its builder. */
typedef struct
{
    GList       *messages;
    const gchar *system_prompt;
    gint         max_tokens;
    gboolean     streaming;
} CliTurnArgs;

/* The usual builder: the class's build_argv, then its build_stdin. */
static gchar **
cli_build_turn(
    AiCliClient  *self,
    gpointer      data,
    gchar       **out_stdin
){
    AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(self);
    CliTurnArgs *turn = data;
    gchar **argv;

    argv = klass->build_argv(self, turn->messages, turn->system_prompt,
                             turn->max_tokens, turn->streaming);
    if (argv != NULL && klass->build_stdin != NULL)
        *out_stdin = klass->build_stdin(self, turn->messages);
    return argv;
}

/**
 * ai_cli_client_prepare_argv_async: (skip)
 * @self: an #AiCliClient
 * @builder: builds argv (argv[0] a placeholder for the executable) and,
 *   optionally, stdin; called before this returns, on this thread
 * @builder_data: passed to @builder
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the thread-default context of the caller
 * @user_data: passed to @callback
 *
 * The general form of ai_cli_client_prepare_launch_async(), for a launch
 * whose command line is not the class's build_argv -- Claude Code's
 * re-prompt.  Whatever @builder spills with ai_cli_client_spill() is
 * written on the worker, with the executable lookup.  Finish with
 * ai_cli_client_prepare_launch_finish().
 */
void
ai_cli_client_prepare_argv_async(
    AiCliClient         *self,
    AiCliArgvBuilder     builder,
    gpointer             builder_data,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *uuid = NULL;
    CliLaunchPrep *prep;
    CliIoPlan *plan;
    GTask *task;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    g_return_if_fail(builder != NULL);

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_cli_client_prepare_argv_async);

    /*
     * Cancellation is judged by the worker and by the finish function,
     * which must see a successful worker's files to remove them.
     */
    g_task_set_check_cancellable(task, FALSE);

    if (g_task_return_error_if_cancelled(task))
    {
        g_object_unref(task);
        return;
    }

    prep = g_new0(CliLaunchPrep, 1);
    prep->client = g_object_ref(self);
    g_task_set_task_data(task, prep, cli_launch_prep_free);

    if (!ai_cli_client_executable_lookup(self, &prep->explicit_path,
                                        &prep->cli_path, &error))
    {
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /* Build argv and stdin here, with their files recorded, not written. */
    uuid = g_uuid_string_random();
    plan = g_new0(CliIoPlan, 1);
    plan->client = self;
    plan->word_prefix = g_strconcat(CLI_SPILL_WORD_PREFIX, uuid, "-", NULL);
    plan->spills = g_ptr_array_new_with_free_func(cli_spill_free);
    plan->retired = g_ptr_array_new_with_free_func(g_free);
    prep->plan = plan;

    g_private_set(&cli_io_plan_key, plan);
    prep->argv = builder(self, builder_data, &prep->stdin_data);
    g_private_set(&cli_io_plan_key, NULL);

    g_task_run_in_thread(task, cli_prepare_thread);
    g_object_unref(task);
}

/**
 * ai_cli_client_prepare_launch_async: (skip)
 * @self: an #AiCliClient
 * @messages: (element-type AiMessage): the conversation; used only before
 *   this returns
 * @system_prompt: (nullable): passed to build_argv
 * @max_tokens: passed to build_argv
 * @streaming: passed to build_argv
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the thread-default context of the caller
 * @user_data: passed to @callback
 *
 * Builds a launch's argv and stdin on this thread, and does the file
 * I/O it needs -- spilled files, the executable lookup -- on a worker.
 * See "Preparing a launch off the caller's thread" above.  Every
 * asynchronous path that starts a turn's CLI goes through here.
 */
void
ai_cli_client_prepare_launch_async(
    AiCliClient         *self,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    gboolean             streaming,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    CliTurnArgs turn;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    if (AI_CLI_CLIENT_GET_CLASS(self)->build_argv == NULL)
    {
        g_task_report_new_error(self, callback, user_data,
                                ai_cli_client_prepare_argv_async,
                                AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "%s does not implement build_argv",
                                G_OBJECT_TYPE_NAME(self));
        return;
    }

    turn.messages = messages;
    turn.system_prompt = system_prompt;
    turn.max_tokens = max_tokens;
    turn.streaming = streaming;
    ai_cli_client_prepare_argv_async(self, cli_build_turn, &turn,
                                     cancellable, callback, user_data);
}

/**
 * ai_cli_client_prepare_launch_finish: (skip)
 * @self: an #AiCliClient
 * @result: the #GAsyncResult
 * @out_stdin: (out) (transfer full) (nullable): the stdin text, or %NULL
 * @error: return location for a #GError
 *
 * Finishes ai_cli_client_prepare_launch_async(): every placeholder in
 * argv is replaced with its file's path, each file is handed to its
 * subclass through the commit callback, and argv[0] is the resolved
 * executable.  Call it on the context the callback ran on.
 *
 * Returns: (transfer full) (nullable): argv ready to spawn, or %NULL
 */
gchar **
ai_cli_client_prepare_launch_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    gchar        **out_stdin,
    GError       **error
){
    CliLaunchPrep *prep;
    GCancellable *cancellable;
    gchar **argv;
    guint i;
    guint j;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    if (out_stdin != NULL)
        *out_stdin = NULL;

    if (!g_task_propagate_boolean(G_TASK(result), error))
        return NULL;

    /*
     * Cancelled after the worker had finished: no spawn.  The files stay
     * uncommitted, so the plan's destructor removes them off this thread.
     */
    cancellable = g_task_get_cancellable(G_TASK(result));
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;

    prep = g_task_get_task_data(G_TASK(result));

    /* From the files' contents, before their words become paths. */
    prep->process_key = cli_launch_process_key(self, prep);

    /* Placeholder words become paths... */
    for (i = 0; prep->argv[i] != NULL; i++)
    {
        if (!ai_cli_client_is_spill_word(prep->argv[i]))
            continue;

        for (j = 0; j < prep->plan->spills->len; j++)
        {
            CliSpill *spill = g_ptr_array_index(prep->plan->spills, j);

            if (g_strcmp0(prep->argv[i], spill->word) == 0)
            {
                g_free(prep->argv[i]);
                prep->argv[i] = g_strdup(spill->path);
                break;
            }
        }
    }

    /* ...and each file becomes the subclass's to remove. */
    for (j = 0; j < prep->plan->spills->len; j++)
    {
        CliSpill *spill = g_ptr_array_index(prep->plan->spills, j);

        spill->commit(self, spill->word, spill->path, spill->user_data);
        spill->committed = TRUE;
    }

    /* build_argv leaves a placeholder in argv[0]; the resolved path wins. */
    argv = g_steal_pointer(&prep->argv);
    g_free(argv[0]);
    argv[0] = g_steal_pointer(&prep->executable);

    if (out_stdin != NULL)
        *out_stdin = g_steal_pointer(&prep->stdin_data);

    return argv;
}

/*
 * ai_cli_client_chat_sync_pipeline:
 *
 * The default synchronous argv/spawn/parse pipeline, without the
 * chat_sync override check.  Private (ai-cli-client-private.h) so that a
 * subclass whose chat_sync only sometimes differs -- AiCodexCliClient,
 * whose exec transport is this pipeline and whose app-server transport
 * is not -- can fall back to it.
 */
AiResponse *
ai_cli_client_chat_sync_pipeline(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    AiCliClientClass *klass;
    AiCliClientPrivate *priv;
    g_autofree gchar *executable = NULL;
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *stdin_data = NULL;
    g_autoptr(GSubprocess) subprocess = NULL;
    g_autofree gchar *stdout_data = NULL;
    g_autofree gchar *stderr_data = NULL;
    AiResponse *response;
    GSubprocessFlags flags;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    klass = AI_CLI_CLIENT_GET_CLASS(self);
    priv = ai_cli_client_get_instance_private(self);

    g_return_val_if_fail(klass->build_argv != NULL, NULL);
    g_return_val_if_fail(klass->parse_json_output != NULL, NULL);

    /* Resolve executable path */
    executable = ai_cli_client_resolve_executable(self, error);
    if (executable == NULL)
    {
        return NULL;
    }

    /* Build command line arguments */
    argv = klass->build_argv(self, messages, priv->system_prompt,
                             priv->max_tokens, FALSE);
    if (argv == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "Failed to build command line arguments");
        return NULL;
    }

    /* Build stdin data if subclass provides it (e.g. for large prompts) */
    if (klass->build_stdin != NULL)
    {
        stdin_data = klass->build_stdin(self, messages);
    }

    /* Replace first element with resolved executable path */
    g_free(argv[0]);
    argv[0] = g_steal_pointer(&executable);

    /* Spawn subprocess — add STDIN_PIPE if we have stdin data */
    flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
    if (stdin_data != NULL)
    {
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }

    /*
     * Through the vfunc, so a subclass that needs more than a working
     * directory -- opencode wants OPENCODE_PERMISSION in the environment --
     * gets it on the synchronous path too, not only when streaming.
     */
    subprocess = ai_cli_client_spawn(self, (const gchar * const *)argv,
                                     flags, error);

    if (subprocess == NULL)
    {
        return NULL;
    }

    /*
     * Wait for completion and capture output — bounded.  The deadline
     * (and the caller's cancellable) kill the child on expiry, so a
     * CLI wedged on a dead network connection can never pin this
     * thread forever; before this bound, one such hang froze a
     * libreclaw session permanently.
     */
    ai_wire_prompt(subprocess, stdin_data);
    if (!ai_subprocess_communicate_utf8_bounded(subprocess,
                                                stdin_data,
                                                priv->process_timeout_ms,
                                                cancellable,
                                                &stdout_data,
                                                &stderr_data,
                                                error))
    {
        return NULL;
    }

    ai_wire_exited(subprocess, stdout_data, stderr_data);

    /* Check exit status */
    if (!g_subprocess_get_successful(subprocess))
    {

        /*
         * A failing CLI usually explains itself in its own output format
         * before it exits -- opencode prints a structured error event on
         * stdout with stderr empty, and grok does much the same. Give the
         * subclass's parser first refusal at turning that into a sentence;
         * reporting the exit status over the top of it hands the caller
         * raw JSON, or an empty string, where a message belongs.
         *
         * Only the parser's *error* is taken. A non-zero exit means the
         * run failed, whatever it managed to print.  A session limit the
         * parser recognised is taken as well: it is the reason, already
         * classified, with its reset (claude-code reads it from its
         * stream-json transcript, ai-glib #23).  So is a login that is
         * gone, which claude-code reads from the same place.
         */
        if (stdout_data != NULL && stdout_data[0] != '\0' &&
            klass->parse_json_output != NULL)
        {
            g_autoptr(GError) parse_error = NULL;
            g_autoptr(AiResponse) parsed = NULL;

            parsed = klass->parse_json_output(self, stdout_data,
                                              &parse_error);

            if (parsed == NULL && parse_error != NULL &&
                parse_error->domain == AI_ERROR &&
                (parse_error->code == AI_ERROR_CLI_EXECUTION ||
                 parse_error->code == AI_ERROR_INVALID_API_KEY ||
                 parse_error->code == AI_ERROR_SESSION_LIMIT))
            {
                /* The CLI's own words, then what the exit adds. */
                ai_cli_client_append_exit_detail(parse_error, subprocess,
                                                 stderr_data);
                g_propagate_error(error, g_steal_pointer(&parse_error));
                return NULL;
            }
        }

        /*
         * Nothing on stdout said why: the exit status (or signal) and
         * the tail of stderr are the message.  describe_exit asks about
         * a signal before an exit status, which would be a critical.
         */
        g_propagate_error(error,
            ai_cli_client_new_exit_error(subprocess, AI_ERROR_CLI_EXECUTION,
                                         stderr_data, stdout_data));
        return NULL;
    }

    /* Parse output */
    if (stdout_data == NULL || stdout_data[0] == '\0')
    {
        g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                    "CLI produced no output");
        return NULL;
    }

    response = klass->parse_json_output(self, stdout_data, error);
    return response;
}

static AiResponse *
cli_client_chat_sync_run(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(self);

    /*
     * If a subclass installs its own chat_sync, defer to it entirely.
     * Used by AiClaudeTmuxClient whose flow (tmux + Stop hook) bears
     * no resemblance to the default argv/spawn/parse pipeline.
     */
    if (klass->chat_sync != NULL)
    {
        /* A full override may launch its CLI some other way, so the
         * tools-disabled refusal is made here as well as at spawn. */
        if (!ai_cli_client_check_tools_internal(self, error))
            return NULL;
        return klass->chat_sync(self, messages, cancellable, error);
    }

    return ai_cli_client_chat_sync_pipeline(self, messages, cancellable,
                                            error);
}

/**
 * ai_cli_client_chat_sync:
 * @self: an #AiCliClient
 * @messages: (element-type AiMessage): the conversation messages
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * Performs a synchronous chat completion request via the CLI.
 * Spawns the CLI subprocess, waits for completion, and parses the output.
 *
 * Returns: (transfer full) (nullable): the #AiResponse, or %NULL on error
 */
AiResponse *
ai_cli_client_chat_sync(
    AiCliClient   *self,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    GError *local_error = NULL;
    AiResponse *response;
    AiCliForkTurn *fork_turn;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    ai_cli_client_note_failed_usage(self, NULL);

    /* Covers the default pipeline and a subclass's chat_sync alike. */
    fork_turn = ai_cli_client_fork_turn_begin(self);
    response = cli_client_chat_sync_run(self, messages, cancellable,
                                        &local_error);
    ai_cli_client_fork_turn_end(self, fork_turn, response);

    /* A usage limit, a 429 or a lapsed login, told apart from any other
     * failed run by the CLI's own words (ai-cli-limit-private.h). */
    if (response == NULL)
    {
        ai_cli_limit_reclassify(self, &local_error);
        g_propagate_error(error, local_error);
    }

    return response;
}

/**
 * ai_cli_client_set_cgroup:
 * @self: an #AiCliClient
 * @cgroup_dir: (nullable): a cgroup v2 directory, or %NULL for none
 * @error: (out) (optional): return location for a #GError
 *
 * Runs every CLI spawned from now on in @cgroup_dir, so that whoever
 * owns that group can end the CLI and everything it started with one
 * write to its cgroup.kill, background jobs included.  A process group
 * does not do that: anything that calls setsid() leaves it.
 *
 * This library never writes cgroup.kill: the directory is the caller's,
 * and may hold other processes.  The caller, or the supervisor that
 * created the cgroup, should write it on teardown.  That is also the
 * only way to end the CLI's descendants after this process is SIGKILLed
 * or OOM-killed: PR_SET_PDEATHSIG reaches the direct child alone.
 *
 * The group's cgroup.procs is opened here (O_CLOEXEC | O_NOFOLLOW |
 * O_NONBLOCK), so a group that cannot be joined is this call's error
 * and not a CLI that never started, and a fifo of that name cannot
 * block the caller.  The file must be on a cgroup v2 filesystem;
 * anything else is %G_IO_ERROR_NOT_DIRECTORY.  The child writes itself
 * into the fd after fork and before exec, so nothing the CLI starts is
 * ever outside it, and O_CLOEXEC drops the fd at exec so the CLI cannot
 * move itself out.  If that write fails after all -- the group was
 * removed since this call -- the child prints why on its stderr and
 * exits 127 without running the CLI.
 *
 * Refused with %AI_ERROR_NOT_SUPPORTED for a class whose CLI is not a
 * child of this process (#AiCliClientClass.cli_outside_tree), which
 * the group would never reach.  %NULL stops using a group.  On an
 * error the previous setting is kept.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.18.3
 */
gboolean
ai_cli_client_set_cgroup(
    AiCliClient  *self,
    const gchar  *cgroup_dir,
    GError      **error
){
    AiCliClientPrivate *priv;
    g_autofree gchar *procs = NULL;
    gint *held = NULL;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);
    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    priv = ai_cli_client_get_instance_private(self);

    if (cgroup_dir != NULL)
    {
        if (AI_CLI_CLIENT_GET_CLASS(self)->cli_outside_tree)
        {
            g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
                        "%s cannot run its CLI in a cgroup: the CLI is not "
                        "a child of this process",
                        G_OBJECT_TYPE_NAME(self));
            return FALSE;
        }

        procs = g_build_filename(cgroup_dir, "cgroup.procs", NULL);
        held = g_atomic_rc_box_new(gint);
        /* NONBLOCK so a fifo cannot park this call. NOFOLLOW so a
         * symlink planted at the final component is not a cgroup.
         * CLOEXEC so the CLI does not inherit a way out of the group. */
        *held = open(procs, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (*held < 0)
        {
            gint saved = errno;

            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                        "cannot join cgroup %s: %s", cgroup_dir,
                        g_strerror(saved));
            g_atomic_rc_box_release(held);
            return FALSE;
        }

        /* open() succeeding is not membership. A regular file named
         * cgroup.procs takes the write and the CLI then runs outside
         * any cgroup. */
        {
            struct statfs fs;

            if (fstatfs(*held, &fs) < 0)
            {
                gint saved = errno;

                g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                            "cannot join cgroup %s: %s", cgroup_dir,
                            g_strerror(saved));
                cgroup_procs_release(held);
                return FALSE;
            }
            if (fs.f_type != (long)CGROUP2_SUPER_MAGIC)
            {
                g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                            "cannot join cgroup %s: cgroup.procs is not on "
                            "a cgroup v2 filesystem",
                            cgroup_dir);
                cgroup_procs_release(held);
                return FALSE;
            }
        }
    }

    /*
     * A kept process stays in the group it started in.  Asked again for
     * the same group, as a host that sets it before every turn does, it
     * is still in the right one.
     */
    {
        struct stat before;
        struct stat after;

        if ((priv->cgroup_procs != NULL) != (held != NULL) ||
            (held != NULL &&
             (fstat(*priv->cgroup_procs, &before) < 0 ||
              fstat(*held, &after) < 0 || before.st_dev != after.st_dev ||
              before.st_ino != after.st_ino)))
            ai_cli_client_end_kept_process(self);
    }

    g_clear_pointer(&priv->cgroup_procs, cgroup_procs_release);
    priv->cgroup_procs = held;

    return TRUE;
}

/*
 * Passed to the child setup. @parent_pid is this process at the moment
 * the launcher was built, which is the process that forks. @cgroup_procs
 * is a snapshot of the cgroup fd, or NULL.
 */
typedef struct
{
    pid_t  parent_pid;
    gint  *cgroup_procs;
    /*
     * One end of a socketpair while ai_cli_launcher_spawnv() spawns,
     * else -1. The child sends its process group and a pidfd of itself
     * down it. Set and cleared by the thread that spawns, around the
     * spawn, so the forked copy of this struct holds it.
     */
    gint   origin_sock;
    /*
     * TRUE only while the spawner thread spawns (see cli_spawner_main()).
     * PR_SET_PDEATHSIG fires when the *thread* that forked exits, so it
     * is requested only for a fork from that thread, which never exits.
     */
    gboolean pdeathsig;
} CliChildSetup;

#define CLI_CHILD_SETUP_KEY "ai-cli-child-setup"

static void
cli_child_setup_free(gpointer data)
{
    CliChildSetup *setup = data;

    if (setup->cgroup_procs != NULL)
        cgroup_procs_release(setup->cgroup_procs);
    g_free(setup);
}

/*
 * Between fork and exec: tell the parent which process group this child
 * is in, with a pidfd of itself attached (SCM_RIGHTS).
 *
 * The pidfd is opened here, not by the parent after the spawn returns.
 * A CLI that exits at once can be reaped by GLib's child watch before
 * the parent gets to pidfd_open(), and the number could by then be
 * somebody else's. A pidfd opened by the child names the child.
 *
 * Async-signal-safe only: syscall, sendmsg, close, memset, memcpy.
 * Nothing is reported on failure; the parent then has no group to
 * reach after the reap, which is the old behaviour.
 */
static void
cli_child_send_origin(gint sock)
{
    struct msghdr msg;
    struct iovec iov;
    union
    {
        gchar          buf[CMSG_SPACE(sizeof(gint))];
        struct cmsghdr align;
    } control;
    pid_t pgid;
    gint pidfd = -1;

    pgid = getpgrp();

#ifdef SYS_pidfd_open
    pidfd = (gint)syscall(SYS_pidfd_open, getpid(), 0);
#endif

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = &pgid;
    iov.iov_len = sizeof(pgid);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    if (pidfd >= 0)
    {
        struct cmsghdr *cmsg;

        msg.msg_control = control.buf;
        msg.msg_controllen = sizeof(control.buf);
        cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(gint));
        memcpy(CMSG_DATA(cmsg), &pidfd, sizeof(gint));
    }

    (void)sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);

    if (pidfd >= 0)
        (void)close(pidfd);
}

/*
 * Between fork and exec: only async-signal-safe calls. No allocation
 * and no GLib. prctl and getppid run before anything that could exec,
 * then the process group, then the cgroup write. One setup, because
 * GLib keeps a single child-setup function.
 *
 * PDEATHSIG is SIGKILL, so the direct child dies when this process
 * dies even if dispose never runs. It is requested only when the fork
 * runs on the spawner thread: the kernel delivers it when the forking
 * thread exits, not the process, and that thread never exits. The getppid check closes the window
 * where this process died before prctl was set. A cgroup does not
 * replace either: the owner can still write cgroup.kill, and this
 * process does not.
 */
static void
cli_child_setup(gpointer user_data)
{
    const CliChildSetup *setup = user_data;
    static const gchar refusal[] = "ai-glib: cannot join the CLI's cgroup\n";

#ifdef PR_SET_PDEATHSIG
    if (setup->pdeathsig)
    {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0)
            _exit(127);
        if (getppid() != setup->parent_pid)
            _exit(127);
    }
#endif

    ai_subprocess_child_setup_own_group(NULL);

    if (setup->origin_sock >= 0)
        cli_child_send_origin(setup->origin_sock);

    if (setup->cgroup_procs == NULL)
        return;

    /* EINTR is the one failure that has not said the group is gone.
     * Anything else means the CLI would start outside it. */
    {
        ssize_t wrote;

        do
            wrote = write(*setup->cgroup_procs, "0", 1);
        while (wrote < 0 && errno == EINTR);

        if (wrote != 1)
        {
            (void)write(STDERR_FILENO, refusal, sizeof(refusal) - 1);
            _exit(127);
        }
    }
}

/*
 * g_environ_setenv() returns NULL, without freeing the array, when the
 * name contains '=' or the value is NULL.  The launcher stores that
 * NULL, and a spawn with no environment inherits this process's.  Skip
 * the variable.  The base environment stays, and so does every other
 * overlay.
 */
static void
launcher_overlay_env(
    GSubprocessLauncher *launcher,
    const gchar         *name,
    const gchar         *value
){
    if (name == NULL || value == NULL || strchr(name, '=') != NULL)
        return;

    g_subprocess_launcher_setenv(launcher, name, value, TRUE);
}

static void
cli_env_changed(AiCliClientPrivate *priv)
{
    priv->env_epoch++;
}

/**
 * ai_cli_client_create_launcher:
 * @self: an #AiCliClient
 * @flags: the subprocess flags
 *
 * A #GSubprocessLauncher with the working directory, the caller's
 * environment and the tool endpoint's environment already applied.
 *
 * The child starts from the environment given to
 * ai_cli_client_set_base_environ(), or from this process's own when
 * none was given; the caller's and the endpoint's variables go on top.
 *
 * Every spawn path must go through this, including a subclass override.
 * Hand-rolling a launcher is how the working directory came to be
 * silently ignored unless skip-permissions happened to be on: the
 * default built one only when cwd was set, an override reproduced that
 * logic, and the two drifted.  One place to apply everything means a
 * new setting cannot be dropped by three of four wrappers.
 *
 * Endpoint variables are applied last, so a scoped credential wins over
 * a caller's general setting of the same name.
 *
 * A cgroup from ai_cli_client_set_cgroup() is snapshotted here. The
 * launcher holds its own reference to that cgroup.procs, so a later
 * set, or freeing the client, does not retarget a launcher already
 * built.
 *
 * Spawned through ai_cli_client_spawn() (or the providers' own
 * launcher spawns), the child also sends its process group and a pidfd
 * of itself to this process before it execs, so a kill still reaches a
 * job it left in that group after GLib has reaped it.  A launcher
 * spawned with g_subprocess_launcher_spawnv() directly records no
 * group.
 *
 * The child moves into its own process group. Spawned through
 * ai_cli_client_spawn() or the providers' launcher spawns, it is forked
 * from one long-lived spawner thread and also asks the kernel for
 * SIGKILL if this process dies (PR_SET_PDEATHSIG), then checks that
 * this process is still its parent. The kernel ties that request to
 * the forking thread, so a launcher spawned directly with
 * g_subprocess_launcher_spawnv() -- maybe from a worker that exits --
 * does not get it. That is the same setup whether or not a cgroup is
 * set. GLib stores one child setup, so the cgroup
 * write is the last step of that function rather than a second one.
 *
 * Returns: (transfer full): a launcher
 */
GSubprocessLauncher *
ai_cli_client_create_launcher(
    AiCliClient      *self,
    GSubprocessFlags  flags
){
    AiCliClientPrivate *priv;
    GSubprocessLauncher *launcher;
    const gchar *cwd;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    launcher = g_subprocess_launcher_new(flags);

    {
        CliChildSetup *setup = g_new0(CliChildSetup, 1);

        setup->parent_pid = getpid();
        setup->origin_sock = -1;
        if (priv->cgroup_procs != NULL)
            setup->cgroup_procs = g_atomic_rc_box_acquire(priv->cgroup_procs);
        g_subprocess_launcher_set_child_setup(launcher, cli_child_setup,
                                              setup, cli_child_setup_free);
        /* Borrowed: the launcher frees @setup with its child setup. */
        g_object_set_data(G_OBJECT(launcher), CLI_CHILD_SETUP_KEY, setup);
    }

    cwd = priv->working_directory;
    if (cwd != NULL && cwd[0] != '\0')
    {
        g_subprocess_launcher_set_cwd(launcher, cwd);
    }

    if (priv->base_environ != NULL)
    {
        g_subprocess_launcher_set_environ(launcher, priv->base_environ);
    }

    if (priv->environment != NULL)
    {
        GHashTableIter iter;
        gpointer k, v;

        g_hash_table_iter_init(&iter, priv->environment);
        while (g_hash_table_iter_next(&iter, &k, &v))
            launcher_overlay_env(launcher, k, v);
    }

    if (priv->tool_endpoint != NULL && priv->tool_endpoint->env != NULL)
    {
        GHashTableIter iter;
        gpointer k, v;

        g_hash_table_iter_init(&iter, priv->tool_endpoint->env);
        while (g_hash_table_iter_next(&iter, &k, &v))
            launcher_overlay_env(launcher, k, v);
    }

    return launcher;
}

/* ── The spawner thread ──────────────────────────────────────────── */

/*
 * PR_SET_PDEATHSIG is tied to the thread that forks, not the process:
 * the kernel sends the signal when that thread exits.  A CLI spawned
 * from a GTask or GThreadPool worker would be SIGKILLed whenever the
 * pool retired that worker -- an ACP agent minutes into a session.
 * libreclaw spawns from such threads (session_chat_blocking, query_rpc,
 * agy_image_worker), so "only on the main thread" would drop the
 * guarantee exactly where it is used.
 *
 * So every launcher spawn forks from one thread, started on first use
 * and never stopped.  The caller blocks until the spawn returns, as it
 * did when it forked itself: g_subprocess_launcher_spawnv() already
 * waits for the child's exec.  The launcher is only touched by the
 * spawner while the caller waits, so it needs no lock of its own.
 */
typedef struct
{
    GSubprocessLauncher  *launcher;
    const gchar * const  *argv;
    GSubprocess          *result;
    GError               *error;
    gboolean              done;
} CliSpawnJob;

static GThread     *cli_spawner_thread;
static GAsyncQueue *cli_spawner_queue;
static GMutex       cli_spawner_lock;
static GCond        cli_spawner_done;

static GSubprocess *
cli_launcher_spawn_here(
    GSubprocessLauncher  *launcher,
    CliChildSetup        *setup,
    const gchar * const  *argv,
    gboolean              pdeathsig,
    GError              **error
);

static gpointer
cli_spawner_main(gpointer data)
{
    (void)data;

    for (;;)
    {
        CliSpawnJob *job = g_async_queue_pop(cli_spawner_queue);
        CliChildSetup *setup;

        setup = g_object_get_data(G_OBJECT(job->launcher),
                                  CLI_CHILD_SETUP_KEY);
        job->result = cli_launcher_spawn_here(job->launcher, setup,
                                              job->argv, TRUE,
                                              &job->error);

        g_mutex_lock(&cli_spawner_lock);
        job->done = TRUE;
        g_cond_broadcast(&cli_spawner_done);
        g_mutex_unlock(&cli_spawner_lock);
    }

    return NULL;
}

/* Start the spawner once.  FALSE if the thread could not be made. */
static gboolean
cli_spawner_ensure(void)
{
    static gsize ready = 0;

    if (g_once_init_enter(&ready))
    {
        GError *error = NULL;

        cli_spawner_queue = g_async_queue_new();
        cli_spawner_thread = g_thread_try_new("ai-cli-spawner",
                                              cli_spawner_main, NULL,
                                              &error);
        if (cli_spawner_thread == NULL)
        {
            g_message("ai-cli: no spawner thread, CLI children get no "
                      "PR_SET_PDEATHSIG: %s", error->message);
            g_clear_error(&error);
        }
        g_once_init_leave(&ready, 1);
    }

    return cli_spawner_thread != NULL;
}

/*
 * Read what cli_child_send_origin() sent and hand it to
 * ai_subprocess_set_origin(). The datagram was queued before the child
 * exec'd, and the spawn returns only after the exec, so it is there
 * now: MSG_DONTWAIT never waits.
 */
static void
cli_receive_origin(GSubprocess *subprocess, gint sock)
{
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *cmsg;
    union
    {
        gchar          buf[CMSG_SPACE(sizeof(gint))];
        struct cmsghdr align;
    } control;
    pid_t pgid = 0;
    gint pidfd = -1;
    ssize_t got;

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = &pgid;
    iov.iov_len = sizeof(pgid);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof(control.buf);

    do
        got = recvmsg(sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    while (got < 0 && errno == EINTR);

    if (got != (ssize_t)sizeof(pgid))
        pgid = 0;

    for (cmsg = got >= 0 ? CMSG_FIRSTHDR(&msg) : NULL;
         cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg))
    {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len == CMSG_LEN(sizeof(gint)))
            memcpy(&pidfd, CMSG_DATA(cmsg), sizeof(gint));
    }

    /* A truncated message is not trusted, and its fd not kept. */
    if (pidfd >= 0 && ((msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) != 0 ||
                       pgid == 0))
    {
        (void)close(pidfd);
        pidfd = -1;
    }

    ai_subprocess_set_origin(subprocess, pgid, pidfd);
}

/*
 * ai_cli_launcher_spawnv:
 * @launcher: a launcher from ai_cli_client_create_launcher()
 * @argv: (array zero-terminated=1): the command
 * @error: return location for a #GError
 *
 * g_subprocess_launcher_spawnv(), and the child reports its process
 * group and a pidfd of itself before it execs, so a kill can still
 * reach its group after GLib has reaped it (VENTURE #301). Every
 * in-tree spawn from a CLI launcher goes through here. A launcher not
 * built by ai_cli_client_create_launcher() is spawned as it is.
 *
 * The fork runs on the spawner thread, whichever thread calls, and only
 * that fork asks for PR_SET_PDEATHSIG (see cli_spawner_main()).
 *
 * Returns: (transfer full): the child, or %NULL with @error set
 */
GSubprocess *
ai_cli_launcher_spawnv(
    GSubprocessLauncher  *launcher,
    const gchar * const  *argv,
    GError              **error
){
    CliChildSetup *setup;
    CliSpawnJob job;

    g_return_val_if_fail(G_IS_SUBPROCESS_LAUNCHER(launcher), NULL);

    setup = g_object_get_data(G_OBJECT(launcher), CLI_CHILD_SETUP_KEY);
    if (setup == NULL)
        return g_subprocess_launcher_spawnv(launcher, argv, error);

    /* Without the spawner: no PDEATHSIG, rather than one tied to a
     * thread that may exit under the CLI. */
    if (!cli_spawner_ensure())
        return cli_launcher_spawn_here(launcher, setup, argv, FALSE, error);

    if (g_thread_self() == cli_spawner_thread)
        return cli_launcher_spawn_here(launcher, setup, argv, TRUE, error);

    memset(&job, 0, sizeof(job));
    job.launcher = launcher;
    job.argv = argv;
    g_async_queue_push(cli_spawner_queue, &job);

    g_mutex_lock(&cli_spawner_lock);
    while (!job.done)
        g_cond_wait(&cli_spawner_done, &cli_spawner_lock);
    g_mutex_unlock(&cli_spawner_lock);

    if (job.result == NULL)
        g_propagate_error(error, job.error);

    return job.result;
}

/*
 * The spawn itself, on whichever thread forks: the socketpair for the
 * child's origin report, and PR_SET_PDEATHSIG when @pdeathsig.  Both
 * fields of @setup are set and cleared around the spawn by this thread,
 * which is the one whose memory the child is forked from.
 */
static GSubprocess *
cli_launcher_spawn_here(
    GSubprocessLauncher  *launcher,
    CliChildSetup        *setup,
    const gchar * const  *argv,
    gboolean              pdeathsig,
    GError              **error
){
    GSubprocess *subprocess;
    gint pair[2] = { -1, -1 };

    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair) != 0)
    {
        pair[0] = -1;
        pair[1] = -1;
    }

    setup->origin_sock = pair[1];
    setup->pdeathsig = pdeathsig;
    subprocess = g_subprocess_launcher_spawnv(launcher, argv, error);
    setup->pdeathsig = FALSE;
    setup->origin_sock = -1;

    if (pair[1] >= 0)
        (void)close(pair[1]);
    if (subprocess != NULL && pair[0] >= 0)
        cli_receive_origin(subprocess, pair[0]);
    if (pair[0] >= 0)
        (void)close(pair[0]);

    return subprocess;
}

/*
 * Default spawn: the launcher, and nothing else.
 *
 * A subclass overrides this only to add something the launcher factory
 * cannot know about; it must still build its launcher with
 * ai_cli_client_create_launcher().
 */
static GSubprocess *
ai_cli_client_real_spawn(
    AiCliClient          *self,
    const gchar * const  *argv,
    GSubprocessFlags      flags,
    GError              **error
){
    g_autoptr(GSubprocessLauncher) launcher = NULL;

    launcher = ai_cli_client_create_launcher(self, flags);

    return ai_cli_launcher_spawnv(launcher, argv, error);
}

/* ── Environment ─────────────────────────────────────────────────── */

static GHashTable *
cli_client_environment(AiCliClientPrivate *priv)
{
    if (priv->environment == NULL)
    {
        priv->environment = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, g_free);
    }

    return priv->environment;
}

/**
 * ai_cli_client_set_env:
 * @self: an #AiCliClient
 * @key: the variable name
 * @value: the value
 *
 * Sets an environment variable for the CLI subprocess.
 *
 * Separate from an endpoint's own environment: revoking an endpoint must
 * not strip a variable the caller set.
 */
void
ai_cli_client_set_env(
    AiCliClient *self,
    const gchar *key,
    const gchar *value
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    g_return_if_fail(key != NULL);

    priv = ai_cli_client_get_instance_private(self);
    g_hash_table_replace(cli_client_environment(priv), g_strdup(key),
                         g_strdup(value));
    cli_env_changed(priv);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ENVIRONMENT]);
}

/**
 * ai_cli_client_unset_env:
 * @self: an #AiCliClient
 * @key: the variable name
 *
 * Removes a variable set with ai_cli_client_set_env().
 */
void
ai_cli_client_unset_env(
    AiCliClient *self,
    const gchar *key
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    g_return_if_fail(key != NULL);

    priv = ai_cli_client_get_instance_private(self);
    if (priv->environment != NULL
        && g_hash_table_remove(priv->environment, key))
    {
        cli_env_changed(priv);
        g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ENVIRONMENT]);
    }
}

/**
 * ai_cli_client_get_env:
 * @self: an #AiCliClient
 * @key: the variable name
 *
 * Returns: (nullable): the value, or %NULL if unset
 */
const gchar *
ai_cli_client_get_env(
    AiCliClient *self,
    const gchar *key
){
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(key != NULL, NULL);

    priv = ai_cli_client_get_instance_private(self);
    if (priv->environment == NULL)
    {
        return NULL;
    }

    return g_hash_table_lookup(priv->environment, key);
}

/**
 * ai_cli_client_get_environment:
 * @self: an #AiCliClient
 *
 * The caller-set variables, not including an endpoint's own.
 *
 * Returns: (transfer none) (element-type utf8 utf8): the table
 */
GHashTable *
ai_cli_client_get_environment(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);

    return cli_client_environment(priv);
}

/**
 * ai_cli_client_set_environment:
 * @self: an #AiCliClient
 * @env: (nullable) (element-type utf8 utf8): the variables, copied
 *
 * Replaces the caller-set environment wholesale.
 */
void
ai_cli_client_set_environment(
    AiCliClient *self,
    GHashTable  *env
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    g_clear_pointer(&priv->environment, g_hash_table_destroy);

    if (env != NULL)
    {
        GHashTableIter iter;
        gpointer k, v;

        g_hash_table_iter_init(&iter, env);
        while (g_hash_table_iter_next(&iter, &k, &v))
        {
            g_hash_table_replace(cli_client_environment(priv), g_strdup(k),
                                 g_strdup(v));
        }
    }

    cli_env_changed(priv);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ENVIRONMENT]);
}

/**
 * ai_cli_client_set_base_environ:
 * @self: an #AiCliClient
 * @envp: (nullable) (array zero-terminated=1): the whole environment,
 *   as `NAME=value` strings, copied
 *
 * Sets the environment a spawned CLI starts from, in place of this
 * process's own.  A variable this process has but @envp lacks does not
 * reach the child.  Variables from ai_cli_client_set_env(),
 * ai_cli_client_set_config_dir() and a tool endpoint still apply on top.
 *
 * Pass %NULL to go back to inheriting this process's environment.
 *
 * claude-tmux refuses an environment: its claude is a child of the shared
 * tmux server and would start from that server's variables whatever is
 * set here.  A refusal leaves the client as it was.
 *
 * Returns: %TRUE when the environment was set, %FALSE with @error set
 *   (%AI_ERROR_NOT_SUPPORTED) when this client cannot honour one
 *
 * Since: 0.31.4
 */
gboolean
ai_cli_client_set_base_environ(
    AiCliClient         *self,
    const gchar * const *envp,
    GError             **error
){
    AiCliClientPrivate *priv;
    GStrv copy;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);
    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    if (envp != NULL && AI_CLI_CLIENT_GET_CLASS(self)->cli_outside_tree)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
                    "%s cannot set its CLI's whole environment: the CLI is "
                    "not a child of this process",
                    G_OBJECT_TYPE_NAME(self));
        return FALSE;
    }

    /* Copied before the old one goes: @envp may be what the getter gave. */
    priv = ai_cli_client_get_instance_private(self);
    copy = g_strdupv((gchar **)envp);
    g_strfreev(priv->base_environ);
    priv->base_environ = copy;
    cli_env_changed(priv);
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BASE_ENVIRON]);

    return TRUE;
}

/**
 * ai_cli_client_get_base_environ:
 * @self: an #AiCliClient
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the
 *   environment set with ai_cli_client_set_base_environ(), or %NULL when
 *   the CLI inherits this process's
 *
 * Since: 0.31.4
 */
const gchar * const *
ai_cli_client_get_base_environ(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);

    return (const gchar * const *)priv->base_environ;
}

/*
 * What the CLI would see for @name with nothing set on top: the base
 * environment when there is one, and then never this process's.
 */
const gchar *
ai_cli_client_inherited_env_internal(
    AiCliClient *self,
    const gchar *name
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

    if (priv->base_environ != NULL)
        return g_environ_getenv(priv->base_environ, name);

    return g_getenv(name);
}

/**
 * ai_cli_client_lookup_env:
 * @self: an #AiCliClient
 * @name: the variable name
 *
 * What the CLI itself will see for @name, by the order a launch uses: the
 * tool endpoint's variables, then ai_cli_client_set_env()'s, then the
 * base environment, or this process's when no base was set.
 *
 * Code that looks for a CLI's files (its home, its config, its sessions)
 * must ask this and not g_getenv(), or it reads another account's.
 *
 * Returns: (transfer none) (nullable): the value, or %NULL if the CLI
 *   will not have the variable
 *
 * Since: 0.31.4
 */
const gchar *
ai_cli_client_lookup_env(
    AiCliClient *self,
    const gchar *name
){
    AiCliClientPrivate *priv;
    const gchar *value = NULL;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(name != NULL, NULL);

    priv = ai_cli_client_get_instance_private(self);
    if (priv->tool_endpoint != NULL && priv->tool_endpoint->env != NULL)
        value = g_hash_table_lookup(priv->tool_endpoint->env, name);
    if (value == NULL && priv->environment != NULL)
        value = g_hash_table_lookup(priv->environment, name);
    if (value == NULL)
        value = ai_cli_client_inherited_env_internal(self, name);

    return value;
}

/* The home directory the CLI will use.  Without a HOME, this user's. */
gchar *
ai_cli_client_dup_home_internal(AiCliClient *self)
{
    const gchar *home = ai_cli_client_lookup_env(self, "HOME");

    return g_strdup(home != NULL && home[0] != '\0' ? home : g_get_home_dir());
}

/* ── Accounts ────────────────────────────────────────────────────── */

/*
 * Sets (or, with @dir NULL, removes) every variable in the class's
 * config_dir_env.  The split on '=' is per entry, so one class can point
 * several variables at subdirectories of the same account directory.
 */
static void
apply_config_dir_env(
    AiCliClient         *self,
    const gchar * const *vars,
    const gchar         *dir
){
    guint i;

    for (i = 0; vars != NULL && vars[i] != NULL; i++)
    {
        const gchar      *eq   = strchr(vars[i], '=');
        g_autofree gchar *name = eq != NULL ? g_strndup(vars[i], (gsize)(eq - vars[i]))
                                            : g_strdup(vars[i]);
        g_autofree gchar *path = NULL;

        if (dir == NULL)
        {
            ai_cli_client_unset_env(self, name);
            continue;
        }

        path = (eq != NULL && eq[1] != '\0') ? g_build_filename(dir, eq + 1, NULL)
                                             : g_strdup(dir);
        ai_cli_client_set_env(self, name, path);
    }
}

/**
 * ai_cli_client_supports_config_dir:
 * @self: an #AiCliClient
 *
 * Whether this CLI can be pointed at a separate account with
 * ai_cli_client_set_config_dir().
 *
 * Returns: %TRUE when a config directory is honoured
 */
gboolean
ai_cli_client_supports_config_dir(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->config_dir_env != NULL;
}

/**
 * ai_cli_client_searches_tools:
 * @self: an #AiCliClient
 *
 * Whether this CLI looks its MCP tools up itself as it needs them, rather
 * than loading every tool's schema into the model's context up front.
 *
 * A class datum (#AiCliClientClass.searches_tools), so a probe client
 * built only to ask -- never run -- answers for every client of its
 * class.  Claude Code and claude-tmux (the same binary) do; grok-build
 * exposes MCP tools only through its own search_tool and use_tool.
 *
 * Returns: %TRUE when the CLI searches tools itself
 */
gboolean
ai_cli_client_searches_tools(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->searches_tools;
}

/**
 * ai_cli_client_takes_images:
 * @self: an #AiCliClient
 *
 * Whether an #AiImageContent in the newest message reaches the model as a
 * picture.  A CLI that does not take one is told only its type and size,
 * so ask first, and give the model the file's path when the answer is
 * %FALSE.
 *
 * A class datum (#AiCliClientClass.takes_images), so a probe client that
 * is never run answers for its class.  #AiAcpClient answers %TRUE, but
 * an ACP agent says for itself, when it starts, whether it takes images;
 * one that does not is run without them and an %AI_EVENT_STATUS says so.
 *
 * Returns: %TRUE when images are sent to the model
 *
 * Since: 0.30.0
 */
gboolean
ai_cli_client_takes_images(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->takes_images;
}

/*
 * GType registration for AiCliForkSupport.
 */
GType
ai_cli_fork_support_get_type(void)
{
    static GType fork_support_type = 0;

    if (g_once_init_enter(&fork_support_type))
    {
        static const GEnumValue values[] = {
            { AI_CLI_FORK_SUPPORT_NONE,
              "AI_CLI_FORK_SUPPORT_NONE", "none" },
            { AI_CLI_FORK_SUPPORT_AT_END,
              "AI_CLI_FORK_SUPPORT_AT_END", "at-end" },
            { 0, NULL, NULL }
        };
        GType type;

        type = g_enum_register_static("AiCliForkSupport", values);
        g_once_init_leave(&fork_support_type, type);
    }

    return fork_support_type;
}

/**
 * ai_cli_client_supports_fork:
 * @self: an #AiCliClient
 *
 * Whether this CLI can resume a session as a copy, so that
 * #AiCliClient:fork-session is accepted.
 *
 * A class datum (#AiCliClientClass.fork_support), so a probe client built
 * only to ask answers for every client of its class.
 *
 * Returns: %TRUE unless the class is %AI_CLI_FORK_SUPPORT_NONE
 *
 * Since: 0.17.0
 */
gboolean
ai_cli_client_supports_fork(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->fork_support !=
           AI_CLI_FORK_SUPPORT_NONE;
}

/**
 * ai_cli_client_get_fork_session:
 * @self: an #AiCliClient
 *
 * Gets #AiCliClient:fork-session.
 *
 * Returns: %TRUE when the next turn resumes the session as a copy
 *
 * Since: 0.17.0
 */
gboolean
ai_cli_client_get_fork_session(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    priv = ai_cli_client_get_instance_private(self);
    return priv->fork_session;
}

/**
 * ai_cli_client_set_fork_session:
 * @self: an #AiCliClient
 * @fork_session: whether the next turn resumes the session as a copy
 *
 * Sets #AiCliClient:fork-session.  On a class that cannot fork
 * (ai_cli_client_supports_fork() is %FALSE) a %TRUE is refused with a
 * warning and the property stays %FALSE: accepting it would let a caller
 * believe the original session is safe from the next turn when it is not.
 *
 * Since: 0.17.0
 */
void
ai_cli_client_set_fork_session(
    AiCliClient *self,
    gboolean     fork_session
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    fork_session = fork_session ? TRUE : FALSE;

    if (fork_session && !ai_cli_client_supports_fork(self))
    {
        g_warning("%s cannot fork a session; fork-session stays FALSE",
                  G_OBJECT_TYPE_NAME(self));
        return;
    }

    if (priv->fork_session == fork_session)
    {
        return;
    }

    priv->fork_session = fork_session;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_FORK_SESSION]);
}

/*
 * The one-shot fork.
 *
 * fork-session describes the next turn only.  Whatever runs a turn takes
 * a snapshot when it starts -- was the fork on, and which session would
 * it copy -- and hands it back with the turn's response when it ends:
 *
 *   - success: the CLI has created the copy and the parser has already
 *     recorded its id (they capture the id as they read it, mid-turn,
 *     so a run cut short can still be resumed).  fork-session is
 *     cleared, so the turn after continues the copy rather than copying
 *     it again.
 *
 *   - failure: the session id goes back to the original.  A streamed
 *     run learns the copy's id from the CLI's first line, long before it
 *     knows whether the turn will succeed, so without this a failed fork
 *     would leave the client pointed at a half-made copy and
 *     fork-session still set -- and the retry would fork the copy.
 *
 * A response whose stop reason is AI_STOP_REASON_ERROR counts as a
 * failure: claude-code reports a turn it could not run (no login, an API
 * refusal) that way, with a successful exit.
 *
 * Kept per turn rather than on the client so that a turn which started
 * without the fork does not consume one set while it was running.
 */
struct _AiCliForkTurn
{
    gchar *original_session_id;
};

AiCliForkTurn *
ai_cli_client_fork_turn_begin(AiCliClient *self)
{
    AiCliClientPrivate *priv;
    AiCliForkTurn *turn;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    if (!priv->fork_session)
    {
        return NULL;
    }

    turn = g_new0(AiCliForkTurn, 1);
    turn->original_session_id = g_strdup(priv->session_id);
    return turn;
}

void
ai_cli_client_fork_turn_end(
    AiCliClient   *self,
    AiCliForkTurn *turn,
    AiResponse    *response
){
    AiCliClientPrivate *priv;
    gboolean succeeded;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    if (turn == NULL)
    {
        return;
    }

    priv = ai_cli_client_get_instance_private(self);
    succeeded = response != NULL &&
                ai_response_get_stop_reason(response) !=
                    AI_STOP_REASON_ERROR;

    if (succeeded)
    {
        ai_cli_client_set_fork_session(self, FALSE);
    }
    else if (g_strcmp0(priv->session_id, turn->original_session_id) != 0)
    {
        ai_cli_client_set_session_id(self, turn->original_session_id);
    }

    g_free(turn->original_session_id);
    g_free(turn);
}

/**
 * ai_cli_client_set_config_dir:
 * @self: an #AiCliClient
 * @config_dir: (nullable): the directory holding this account's login and
 *   settings, or %NULL for the CLI's default account
 * @error: return location for a #GError
 *
 * Runs the CLI under a separate account, by pointing the variables the
 * CLI reads for its configuration and credentials at @config_dir --
 * `CLAUDE_CONFIG_DIR`, `CODEX_HOME`, `GROK_HOME`, or opencode's XDG
 * directories.  Two clients with different directories are two logins
 * on one machine.
 *
 * The directory is not created: a CLI run against an empty one asks for
 * a login, which is the remedy, whereas a directory made here by a typo
 * would look like an account nobody can find.
 *
 * A tool endpoint already in force is revoked and re-applied around the
 * change, because a CLI such as grok builds its endpoint from the very
 * variable this moves.  When it cannot be re-applied under the new
 * account, the change is undone: the previous account is put back and
 * the endpoint re-applied to it, so a %FALSE return leaves the client on
 * the account it had.  If even that re-apply fails the endpoint stays
 * off, and the error says so.
 *
 * Returns: %TRUE on success; %FALSE with %AI_ERROR_NOT_SUPPORTED when the
 *   CLI keeps its login where no variable reaches (cursor-agent and
 *   antigravity read `$HOME`), or with the endpoint's error when it
 *   cannot follow the account
 */
gboolean
ai_cli_client_set_config_dir(
    AiCliClient  *self,
    const gchar  *config_dir,
    GError      **error
){
    AiCliClientPrivate     *priv;
    AiCliClientClass       *klass;
    const AiAgentEndpoint  *endpoint;
    AiAgentEndpoint        *held = NULL;
    gchar                  *previous;
    gboolean                ok   = TRUE;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    priv  = ai_cli_client_get_instance_private(self);
    klass = AI_CLI_CLIENT_GET_CLASS(self);

    if (config_dir != NULL && *config_dir == '\0')
        config_dir = NULL;

    if (config_dir != NULL && klass->config_dir_env == NULL)
    {
        g_set_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
                    "%s cannot run under a separate account: it keeps its login "
                    "under $HOME, which no setting here moves",
                    G_OBJECT_TYPE_NAME(self));
        return FALSE;
    }

    if (g_strcmp0(priv->config_dir, config_dir) == 0)
        return TRUE;

    /* Take the endpoint off first, so its revoke restores the old account. */
    endpoint = priv->tool_endpoint;
    if (endpoint != NULL)
    {
        held = ai_agent_endpoint_copy(endpoint);
        if (!ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(self), NULL, error))
        {
            ai_agent_endpoint_free(held);
            return FALSE;
        }
    }

    previous = g_steal_pointer(&priv->config_dir);
    apply_config_dir_env(self, klass->config_dir_env, NULL);
    priv->config_dir = g_strdup(config_dir);
    if (config_dir != NULL)
        apply_config_dir_env(self, klass->config_dir_env, config_dir);

    if (held != NULL)
    {
        g_autoptr(GError) local_error = NULL;

        ok = ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(self), held,
                                             &local_error);
        if (!ok)
        {
            g_autoptr(GError) restore_error = NULL;

            /*
             * Failing here used to leave the client on the new account with
             * the endpoint gone, and report FALSE as if nothing had changed
             * (VENTURE #833).  Undo the move, and give the endpoint back to
             * the account it was working on.
             */
            apply_config_dir_env(self, klass->config_dir_env, NULL);
            g_free(priv->config_dir);
            priv->config_dir = g_steal_pointer(&previous);
            if (priv->config_dir != NULL)
                apply_config_dir_env(self, klass->config_dir_env, priv->config_dir);

            if (!ai_tool_endpoint_consumer_apply(AI_TOOL_ENDPOINT_CONSUMER(self), held,
                                                 &restore_error))
                g_prefix_error(&local_error,
                               "the account was not changed, and its tool endpoint "
                               "could not be restored (%s): ",
                               restore_error->message);
            else
                g_prefix_error(&local_error,
                               "the account was not changed: ");
            g_propagate_error(error, g_steal_pointer(&local_error));
        }
        ai_agent_endpoint_free(held);
    }

    g_free(previous);
    return ok;
}

/**
 * ai_cli_client_get_config_dir:
 * @self: an #AiCliClient
 *
 * Returns: (transfer none) (nullable): the account directory set with
 *   ai_cli_client_set_config_dir(), or %NULL for the default account
 */
const gchar *
ai_cli_client_get_config_dir(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);
    return priv->config_dir;
}

/* ── AiToolEndpointConsumer ──────────────────────────────────────── */

/**
 * ai_cli_client_get_tool_endpoint:
 * @self: an #AiCliClient
 *
 * Returns: (transfer none) (nullable): the endpoint in force, or %NULL
 */
const AiAgentEndpoint *
ai_cli_client_get_tool_endpoint(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    priv = ai_cli_client_get_instance_private(self);

    return priv->tool_endpoint;
}

static const gchar * const *
ai_cli_client_endpoint_kinds(AiToolEndpointConsumer *consumer)
{
    /*
     * Every CLI client accepts the environment kind whether or not its
     * class named one: the base applies AiAgentEndpoint.env at spawn for
     * all of them, so refusing it would be a lie.
     */
    static const gchar * const env_only[] = { AI_ENDPOINT_KIND_ENV, NULL };
    AiCliClientClass *klass;

    klass = AI_CLI_CLIENT_GET_CLASS(consumer);

    if (klass->endpoint_kinds != NULL)
    {
        return klass->endpoint_kinds;
    }

    return env_only;
}

static const AiAgentEndpoint *
ai_cli_client_endpoint_get(AiToolEndpointConsumer *consumer)
{
    return ai_cli_client_get_tool_endpoint(AI_CLI_CLIENT(consumer));
}

static gboolean
ai_cli_client_endpoint_apply(
    AiToolEndpointConsumer *consumer,
    const AiAgentEndpoint  *endpoint,
    GError                **error
){
    AiCliClient *self = AI_CLI_CLIENT(consumer);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(self);

    if (endpoint != NULL
        && !ai_tool_endpoint_consumer_supports_kind(consumer, endpoint->kind))
    {
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "%s does not take a '%s' tool endpoint",
                    G_OBJECT_TYPE_NAME(self),
                    endpoint->kind != NULL ? endpoint->kind : "(none)");
        return FALSE;
    }

    /*
     * Store before delivering, so that endpoint_applied can read the new
     * state back -- and so the environment the launcher applies is in
     * place whether or not a subclass has anything else to do.
     */
    /* A running CLI read its MCP servers when it started. */
    ai_cli_client_end_kept_process(self);
    g_clear_pointer(&priv->tool_endpoint, ai_agent_endpoint_free);
    if (endpoint != NULL)
    {
        priv->tool_endpoint = ai_agent_endpoint_copy(endpoint);
    }
    cli_env_changed(priv);

    if (klass->endpoint_applied != NULL
        && !klass->endpoint_applied(self, priv->tool_endpoint, error))
    {
        /* A half-applied endpoint is worse than none: drop it rather
         * than leave the caller believing a failed grant took. */
        g_clear_pointer(&priv->tool_endpoint, ai_agent_endpoint_free);
        g_object_notify_by_pspec(G_OBJECT(self),
                                 properties[PROP_TOOL_ENDPOINT]);
        return FALSE;
    }

    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TOOL_ENDPOINT]);

    return TRUE;
}

/*
 * Asynchronous apply (VENTURE #413).
 *
 * The synchronous apply waits for the worker a subclass reads its grant
 * on, so a host on a main loop -- libreclaw's sessions -- blocked on it.
 * Here the subclass's registered prepare hook runs that worker without
 * waiting, and the endpoint is stored and notified from the callback, on
 * the caller's context.  A subclass with no hook, or an endpoint its hook
 * says needs no I/O, is applied inline: that path touches no file.
 */
typedef struct
{
    AiCliEndpointPrepareAsync  prepare_async;
    AiCliEndpointPrepareFinish prepare_finish;
} CliEndpointPrepare;

static GQuark
cli_endpoint_prepare_quark(void)
{
    return g_quark_from_static_string("ai-cli-client-endpoint-prepare");
}

void
ai_cli_client_class_set_endpoint_prepare(
    AiCliClientClass          *klass,
    AiCliEndpointPrepareAsync  prepare_async,
    AiCliEndpointPrepareFinish prepare_finish
){
    CliEndpointPrepare *hooks;

    g_return_if_fail(AI_IS_CLI_CLIENT_CLASS(klass));
    g_return_if_fail(prepare_async != NULL && prepare_finish != NULL);

    /* Type data lives as long as the type, which is the process. */
    hooks = g_new0(CliEndpointPrepare, 1);
    hooks->prepare_async = prepare_async;
    hooks->prepare_finish = prepare_finish;
    g_type_set_qdata(G_TYPE_FROM_CLASS(klass), cli_endpoint_prepare_quark(), hooks);
}

static const CliEndpointPrepare *
cli_endpoint_prepare_lookup(AiCliClient *self)
{
    GType type;

    for (type = G_OBJECT_TYPE(self); type != 0 && type != AI_TYPE_CLI_CLIENT;
         type = g_type_parent(type))
    {
        CliEndpointPrepare *hooks = g_type_get_qdata(type, cli_endpoint_prepare_quark());

        if (hooks != NULL)
            return hooks;
    }
    return NULL;
}

typedef struct
{
    AiAgentEndpoint          *endpoint;
    const CliEndpointPrepare *hooks;
} CliEndpointApply;

static void
cli_endpoint_apply_free(gpointer data)
{
    CliEndpointApply *apply = data;

    g_clear_pointer(&apply->endpoint, ai_agent_endpoint_free);
    g_free(apply);
}

/* Caller's context: the worker is done; commit, store and notify. */
static void
cli_endpoint_prepared(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GTask *task = user_data;
    AiCliClient *self = AI_CLI_CLIENT(source);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    CliEndpointApply *apply = g_task_get_task_data(task);
    GError *error = NULL;

    /* Stored before the commit, as the synchronous apply does, so the
     * subclass's commit can read the new endpoint back. */
    /* A running CLI read its MCP servers when it started. */
    ai_cli_client_end_kept_process(self);
    g_clear_pointer(&priv->tool_endpoint, ai_agent_endpoint_free);
    priv->tool_endpoint = g_steal_pointer(&apply->endpoint);
    cli_env_changed(priv);

    if (!apply->hooks->prepare_finish(self, result, &error))
    {
        g_clear_pointer(&priv->tool_endpoint, ai_agent_endpoint_free);
        g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TOOL_ENDPOINT]);
        g_task_return_error(task, error);
    }
    else
    {
        g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TOOL_ENDPOINT]);
        g_task_return_boolean(task, TRUE);
    }
    g_object_unref(task);
}

static void
ai_cli_client_endpoint_apply_async(
    AiToolEndpointConsumer *consumer,
    const AiAgentEndpoint  *endpoint,
    GCancellable           *cancellable,
    GAsyncReadyCallback     callback,
    gpointer                user_data
){
    AiCliClient *self = AI_CLI_CLIENT(consumer);
    const CliEndpointPrepare *hooks;
    CliEndpointApply *apply;
    GError *error = NULL;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_cli_client_endpoint_apply_async);
    /* The answer must describe the state committed, cancelled or not. */
    g_task_set_check_cancellable(task, FALSE);

    if (endpoint != NULL
        && !ai_tool_endpoint_consumer_supports_kind(consumer, endpoint->kind))
    {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "%s does not take a '%s' tool endpoint",
                                G_OBJECT_TYPE_NAME(self),
                                endpoint->kind != NULL ? endpoint->kind : "(none)");
        g_object_unref(task);
        return;
    }

    hooks = cli_endpoint_prepare_lookup(self);
    if (hooks != NULL)
    {
        apply = g_new0(CliEndpointApply, 1);
        apply->endpoint = endpoint != NULL ? ai_agent_endpoint_copy(endpoint) : NULL;
        apply->hooks = hooks;
        g_task_set_task_data(task, apply, cli_endpoint_apply_free);
        if (hooks->prepare_async(self, endpoint, cancellable,
                                 cli_endpoint_prepared, task))
            return;   /* the task's reference rides with the worker */
    }

    /* Nothing to read or write: the inline apply does no I/O. */
    if (!ai_cli_client_endpoint_apply(consumer, endpoint, &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
ai_cli_client_endpoint_apply_finish(
    AiToolEndpointConsumer *consumer,
    GAsyncResult           *result,
    GError                **error
){
    g_return_val_if_fail(g_task_is_valid(result, consumer), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
ai_cli_client_endpoint_consumer_init(AiToolEndpointConsumerInterface *iface)
{
    iface->get_supported_kinds = ai_cli_client_endpoint_kinds;
    iface->apply_endpoint      = ai_cli_client_endpoint_apply;
    iface->apply_endpoint_async  = ai_cli_client_endpoint_apply_async;
    iface->apply_endpoint_finish = ai_cli_client_endpoint_apply_finish;
    iface->get_endpoint        = ai_cli_client_endpoint_get;
}

static gchar *
ai_cli_client_steer_dup_turn_id(AiSteerable *steerable)
{
    return ai_cli_steer_dup_turn_id(AI_CLI_CLIENT(steerable));
}

static AiSteerResult
ai_cli_client_steer_finish(
    AiSteerable   *steerable,
    GAsyncResult  *result,
    GError       **error
){
    return ai_cli_steer_finish(AI_CLI_CLIENT(steerable), result, error);
}

/*
 * Every CLI wrapper is an AiSteerable, so a caller can ask any of them.
 * The base says no: can_steer stays FALSE and no steer_async is set, and
 * ai_steerable_steer_async() refuses on that alone.  A wrapper whose CLI
 * accepts input mid-turn implements the interface again with can_steer
 * TRUE and a steer_async of its own -- and from then on the shared
 * stream reader keeps that class's stdin open for the whole turn (see
 * ai-cli-steer-private.h).
 */
static void
ai_cli_client_steerable_init(AiSteerableInterface *iface)
{
    iface->can_steer    = FALSE;
    iface->dup_turn_id  = ai_cli_client_steer_dup_turn_id;
    iface->steer_async  = NULL;
    iface->steer_finish = ai_cli_client_steer_finish;
}

/*
 * Every CLI wrapper is an AiInteractive, so a caller can ask any of them
 * whether it puts questions to a person.  The base says no; a wrapper
 * whose CLI has a protocol for it implements the interface again.
 */
static void
ai_cli_client_interactive_init(AiInteractiveInterface *iface)
{
    iface->can_ask = NULL;
    iface->refusal = NULL;
}

gboolean
ai_cli_client_asks_internal(AiCliClient *self, gboolean skip_permissions)
{
    return !skip_permissions &&
           ai_interactive_has_handler(AI_INTERACTIVE(self));
}

/* ------------------------------------------------------------------ */
/* One permission vocabulary                                           */
/* ------------------------------------------------------------------ */

typedef struct
{
    const AiCliModeRow *rows;
    AiCliModeCheck      check;
    const gchar        *missing;
} CliModes;

static GQuark
cli_modes_quark(void)
{
    return g_quark_from_static_string("ai-cli-client-modes");
}

/* Type data, for the reason the endpoint hooks give. */
void
ai_cli_client_class_set_modes(
    AiCliClientClass   *klass,
    const AiCliModeRow *rows,
    AiCliModeCheck      check,
    const gchar        *missing
){
    CliModes *modes;

    g_return_if_fail(AI_IS_CLI_CLIENT_CLASS(klass));
    g_return_if_fail(rows != NULL);

    modes = g_new0(CliModes, 1);
    modes->rows = rows;
    modes->check = check;
    modes->missing = missing;
    g_type_set_qdata(G_TYPE_FROM_CLASS(klass), cli_modes_quark(), modes);
}

static const CliModes *
cli_modes_lookup(AiCliClient *self)
{
    GType type;

    for (type = G_OBJECT_TYPE(self); type != 0 && type != AI_TYPE_CLI_CLIENT;
         type = g_type_parent(type))
    {
        CliModes *modes = g_type_get_qdata(type, cli_modes_quark());

        if (modes != NULL)
            return modes;
    }
    return NULL;
}

static const AiCliModeRow *
cli_mode_row(const CliModes *modes, AiPermissionMode mode)
{
    const AiCliModeRow *row;

    for (row = modes != NULL ? modes->rows : NULL;
         row != NULL && row->mode != AI_PERMISSION_MODE_DEFAULT; row++)
    {
        if (row->mode == mode)
            return row;
    }
    return NULL;
}

/* Writes @row (NULL for DEFAULT: nothing granted) to the provider's own settings. */
static void
cli_mode_apply(
    AiCliClient        *self,
    const CliModes     *modes,
    const AiCliModeRow *row
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    const AiCliModeRow *other;

    priv->applying_mode = TRUE;
    g_object_freeze_notify(G_OBJECT(self));

    for (other = modes->rows; other->mode != AI_PERMISSION_MODE_DEFAULT; other++)
    {
        g_autofree gchar *held = NULL;

        if (other->property == NULL)
            continue;
        g_object_get(self, other->property, &held, NULL);
        if (held != NULL && g_strcmp0(held, other->value) == 0)
            g_object_set(self, other->property, NULL, NULL);
    }
    /* A bypass and a narrower setting contradict each other, and codex
     * refuses to start on both: whatever the host had set there goes. */
    if (row != NULL && row->skip)
        for (other = modes->rows; other->mode != AI_PERMISSION_MODE_DEFAULT; other++)
            if (other->property != NULL && g_str_equal(other->property, "sandbox"))
                g_object_set(self, other->property, NULL, NULL);

    g_object_set(self, "skip-permissions", row != NULL && row->skip, NULL);
    if (row != NULL && row->property != NULL)
        g_object_set(self, row->property, row->value, NULL);

    g_object_thaw_notify(G_OBJECT(self));
    priv->applying_mode = FALSE;
}

/*
 * One of the settings a mode is made of was changed by hand: the mode no
 * longer describes what is in force.
 */
static void
ai_cli_client_notify(GObject *object, GParamSpec *pspec)
{
    AiCliClient *self = AI_CLI_CLIENT(object);
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    const CliModes *modes;
    const AiCliModeRow *row;
    gboolean ours;

    if (priv->access_mode != AI_PERMISSION_MODE_DEFAULT && !priv->applying_mode)
    {
        modes = cli_modes_lookup(self);
        ours = g_str_equal(pspec->name, "skip-permissions");
        for (row = modes != NULL ? modes->rows : NULL;
             !ours && row != NULL && row->mode != AI_PERMISSION_MODE_DEFAULT;
             row++)
            ours = row->property != NULL &&
                   g_str_equal(pspec->name, row->property);
        if (ours)
        {
            priv->access_mode = AI_PERMISSION_MODE_DEFAULT;
            g_object_notify_by_pspec(object, properties[PROP_ACCESS_MODE]);
        }
    }

    if (G_OBJECT_CLASS(ai_cli_client_parent_class)->notify != NULL)
        G_OBJECT_CLASS(ai_cli_client_parent_class)->notify(object, pspec);
}

/**
 * ai_cli_client_supports_access_mode:
 * @self: an #AiCliClient
 * @mode: an #AiPermissionMode
 * @reason: (out) (optional) (nullable) (transfer full): why not
 *
 * Whether this CLI, as the client is set up now, enforces @mode by itself.
 * %AI_PERMISSION_MODE_DEFAULT always is: it asks for nothing.
 *
 * Returns: whether ai_cli_client_set_access_mode() would take @mode as it is
 *
 * Since: 0.33.0
 */
gboolean
ai_cli_client_supports_access_mode(
    AiCliClient       *self,
    AiPermissionMode   mode,
    gchar            **reason
){
    const CliModes *modes;
    const gchar *why = NULL;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    if (reason != NULL)
        *reason = NULL;
    if (mode == AI_PERMISSION_MODE_DEFAULT)
        return TRUE;

    modes = cli_modes_lookup(self);
    if (cli_mode_row(modes, mode) != NULL)
        why = modes->check != NULL ? modes->check(self, mode) : NULL;
    else if (modes != NULL && modes->missing != NULL)
        why = modes->missing;
    else
        why = "ai-glib has no verified way to make this CLI keep to it.";

    if (why == NULL)
        return TRUE;
    if (reason != NULL)
        *reason = g_strdup_printf("%s is not available here: %s",
                                  ai_permission_mode_get_label(mode), why);
    return FALSE;
}

/**
 * ai_cli_client_get_access_mode:
 * @self: an #AiCliClient
 *
 * Returns: the mode in force; %AI_PERMISSION_MODE_DEFAULT when the
 *   provider's own settings decide
 *
 * Since: 0.33.0
 */
AiPermissionMode
ai_cli_client_get_access_mode(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), AI_PERMISSION_MODE_DEFAULT);

    priv = ai_cli_client_get_instance_private(self);
    return priv->access_mode;
}

/**
 * ai_cli_client_set_access_mode:
 * @self: an #AiCliClient
 * @mode: the mode wanted
 * @reason: (out) (optional) (nullable) (transfer full): why it is not the
 *   one in force, as a sentence for a person
 *
 * Sets #AiCliClient:access-mode for the turns started from now on.
 *
 * A mode this CLI does not enforce is replaced by
 * %AI_PERMISSION_MODE_SUPERVISED.  When it does not enforce that either,
 * nothing changes.  It is never replaced by something that allows more.
 * %AI_PERMISSION_MODE_DEFAULT takes back what an earlier mode granted.
 *
 * Returns: the mode now in force
 *
 * Since: 0.33.0
 */
AiPermissionMode
ai_cli_client_set_access_mode(
    AiCliClient       *self,
    AiPermissionMode   mode,
    gchar            **reason
){
    AiCliClientPrivate *priv;
    const CliModes *modes;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), AI_PERMISSION_MODE_DEFAULT);

    priv = ai_cli_client_get_instance_private(self);
    modes = cli_modes_lookup(self);
    if (!ai_cli_client_supports_access_mode(self, mode, reason))
    {
        mode = AI_PERMISSION_MODE_SUPERVISED;
        if (!ai_cli_client_supports_access_mode(self, mode, NULL))
            return priv->access_mode;
    }

    /* Nothing was granted through here, so nothing is taken back. */
    if (mode == AI_PERMISSION_MODE_DEFAULT &&
        priv->access_mode == AI_PERMISSION_MODE_DEFAULT)
        return mode;

    cli_mode_apply(self, modes, cli_mode_row(modes, mode));
    if (priv->access_mode != mode)
    {
        priv->access_mode = mode;
        g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ACCESS_MODE]);
    }
    return mode;
}

/**
 * ai_cli_client_events_to_delta:
 * @events: (nullable) (element-type AiEvent): events from one parsed line
 *
 * Concatenates the text of every %AI_EVENT_TEXT_DELTA in @events.
 *
 * This is the inverse of the default @parse_stream_events, and it is what
 * lets a subclass implement the richer vfunc as its single source of truth
 * while still answering the older @parse_stream_line contract:
 *
 * |[<!-- language="C" -->
 * static gboolean
 * my_parse_stream_line (AiCliClient *c, const gchar *line, AiResponse *r,
 *                       gchar **delta_text, GError **error)
 * {
 *     g_autoptr(GPtrArray) events =
 *         g_ptr_array_new_with_free_func ((GDestroyNotify) ai_event_unref);
 *
 *     if (!my_parse_stream_events (c, line, r, events, error))
 *         return FALSE;
 *
 *     *delta_text = ai_cli_client_events_to_delta (events);
 *     return TRUE;
 * }
 * ]|
 *
 * Reasoning is deliberately excluded: the old contract's caller treats what
 * it gets back as the answer.
 *
 * Returns: (transfer full) (nullable): the concatenated text, or %NULL when
 *   there was none
 */
gchar *
ai_cli_client_events_to_delta(GPtrArray *events)
{
    GString *acc;
    guint i;

    if (events == NULL || events->len == 0)
    {
        return NULL;
    }

    acc = g_string_new(NULL);

    for (i = 0; i < events->len; i++)
    {
        AiEvent *event = g_ptr_array_index(events, i);

        if (ai_event_get_kind(event) == AI_EVENT_TEXT_DELTA)
        {
            const gchar *text = ai_event_get_text(event);

            if (text != NULL)
            {
                g_string_append(acc, text);
            }
        }
    }

    if (acc->len == 0)
    {
        g_string_free(acc, TRUE);
        return NULL;
    }

    return g_string_free(acc, FALSE);
}

/**
 * ai_cli_client_spawn:
 * @self: an #AiCliClient
 * @argv: (array zero-terminated=1): the command line, argv[0] already resolved
 * @flags: subprocess flags
 * @error: (out) (optional): return location for a #GError
 *
 * Launches the CLI through the @spawn vfunc.
 *
 * Returns: (transfer full) (nullable): the child, or %NULL on error
 */
/*
 * Refuse an argument the kernel will refuse, and say which one.
 *
 * `execve` caps a *single* argument at MAX_ARG_STRLEN -- 32 pages,
 * 131072 bytes including the terminating NUL, so the longest that works
 * is 131071.  That is not ARG_MAX, which is the total and is 2MB on an
 * ordinary machine; headroom in the total buys nothing, which is what
 * makes the failure read as impossible until you know the per-argument
 * limit exists.  Measured, not recalled: 131071 bytes in one argument
 * runs and 131072 is E2BIG.
 *
 * The kernel's own answer is `Argument list too long`, which names
 * neither the argument, its size, nor the limit -- and GLib reports it as
 * "Failed to execute child process", one layer further from the cause.
 * A system prompt is assembled from an agent's identity files, so it
 * grows with what the product itself writes, and the whole thing
 * presents as a broken CLI or a bad install rather than as configuration
 * that has outgrown a limit.
 *
 * The prompts no longer travel this way -- they are spilled to a file by
 * emit_prompt_file_flag() -- but a backend with no file-taking flag has
 * nowhere else to put one, and every future flag is a candidate.  So the
 * check lives at the one place every backend spawns through, rather than
 * beside any particular argument.
 */
static gboolean
argv_fits_in_an_exec(const gchar * const *argv, GError **error)
{
    gsize i;

    for (i = 0; argv[i] != NULL; i++)
    {
        g_autofree gchar *named = NULL;
        gsize length = strlen(argv[i]);

        if (length < AI_CLI_ARG_LIMIT)
            continue;

        /*
         * The flag it belongs to rather than the value: the value is by
         * definition too long to put in an error message, and the flag
         * is the thing somebody can act on.
         *
         * Only when the word before it really is one, though.  Naming
         * argv[i - 1] unconditionally reported the *program* for a long
         * first argument -- "/bin/true is 131072 bytes" -- which sends
         * whoever reads it to look at the wrong thing entirely.
         */
        if (i > 0 && argv[i - 1][0] == '-')
            named = g_strdup(argv[i - 1]);
        else
            named = g_strdup_printf("argument %" G_GSIZE_FORMAT, i);

        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "%s is %" G_GSIZE_FORMAT " bytes, over the "
                    "%d-byte limit on a single command-line argument "
                    "(MAX_ARG_STRLEN, which is not ARG_MAX -- room in the "
                    "total does not help). The kernel refuses the whole "
                    "call with \"Argument list too long\" and names none of "
                    "this",
                    named, length, AI_CLI_ARG_LIMIT);

        return FALSE;
    }

    return TRUE;
}

/*
 * Remember @subprocess until dispose. A child that has already been
 * reaped is dropped here, so a long-lived client does not keep a
 * GSubprocess for every command it has ever run. kill() only: this
 * runs on the spawn caller, which may be the main loop.
 */
static void
cli_client_track(AiCliClient *self, GSubprocess *subprocess)
{
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    guint i;

    g_mutex_lock(&priv->children_lock);
    if (!priv->disposed && priv->children != NULL)
    {
        i = priv->children->len;
        while (i > 0)
        {
            GSubprocess *old;

            i--;
            old = g_ptr_array_index(priv->children, i);

            /* Kept while the child, or a job it left in its group,
             * runs: dispose has to reach that job (VENTURE #301). */
            if (ai_subprocess_tree_alive(old))
                continue;

            g_ptr_array_remove_index(priv->children, i);
        }

        g_ptr_array_add(priv->children, g_object_ref(subprocess));
    }
    g_mutex_unlock(&priv->children_lock);
}

/*
 * ai_cli_client_keep_process:
 * @self: an #AiCliClient
 * @skip: (nullable): tells the words that name the conversation from the
 *   ones that shape the process; %NULL keeps none
 * @idle_ms: how long a kept process waits for a turn, 0 for no limit
 *
 * Whether the next streamed turn's process stays up for the turn after
 * it.  For a subclass whose CLI takes its prompts as lines on stdin and
 * whose parser calls ai_cli_stream_note_prompt() and
 * ai_cli_stream_turn_over(); without those a process is never kept.
 */
void
ai_cli_client_keep_process(
    AiCliClient   *self,
    AiCliKeptSkip  skip,
    guint          idle_ms
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->keep_skip = skip != NULL && ai_cli_kept_available() ? skip : NULL;
    priv->keep_idle_ms = idle_ms;

    if (priv->keep_skip == NULL)
        ai_cli_client_end_kept_process(self);
}

void
ai_cli_client_set_warm_start(
    AiCliClient    *self,
    AiCliWarmInput  warm,
    AiCliColdInput  cold,
    const gchar    *detail
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);
    priv->warm_input = warm;
    priv->cold_input = cold;
    g_free(priv->keep_detail);
    priv->keep_detail = g_strdup(detail);
}

/*
 * ai_cli_client_end_kept_process:
 * @self: an #AiCliClient
 *
 * Lets the kept process go, if one is waiting for a turn, and counts a
 * turn: a run still going will not be kept either.  Returns at once.
 */
void
ai_cli_client_end_kept_process(AiCliClient *self)
{
    AiCliClientPrivate *priv;
    AiCliKept *kept;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    priv = ai_cli_client_get_instance_private(self);

    g_mutex_lock(&priv->children_lock);
    kept = g_steal_pointer(&priv->kept);
    priv->turn_serial++;
    g_mutex_unlock(&priv->children_lock);

    if (kept == NULL)
        return;
    if (ai_cli_kept_claim(kept))
        ai_cli_kept_let_go(kept);
    ai_cli_kept_unref(kept);
}

/* Whether a process is waiting for the next turn. */
gboolean
ai_cli_client_has_kept_process(AiCliClient *self)
{
    AiCliClientPrivate *priv;
    gboolean idle;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    priv = ai_cli_client_get_instance_private(self);
    g_mutex_lock(&priv->children_lock);
    idle = priv->kept != NULL && ai_cli_kept_is_idle(priv->kept);
    g_mutex_unlock(&priv->children_lock);

    return idle;
}

/*
 * The kept process, claimed, when a turn started with @key may run in it.
 * One that will not do is left for the spawn that follows to let go.
 */
static AiCliKept *
cli_client_take_kept(AiCliClient *self, const gchar *key)
{
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    AiCliKept *kept = NULL;

    /* A fork is a new conversation, which only a new process opens. */
    if (key == NULL || !priv->session_persistence || priv->fork_session)
        return NULL;

    g_mutex_lock(&priv->children_lock);
    if (priv->kept != NULL && ai_cli_kept_is_idle(priv->kept) &&
        ai_cli_kept_matches(priv->kept, key, priv->session_id) &&
        ai_cli_kept_claim(priv->kept))
    {
        kept = g_steal_pointer(&priv->kept);
        priv->turn_serial++;
    }
    g_mutex_unlock(&priv->children_lock);

    return kept;
}

/*
 * Keep @kept for the next turn, unless the client has begun another one
 * since @serial: that turn's process knows more of the conversation.
 * Takes @kept.
 */
static void
cli_client_store_kept(AiCliClient *self, AiCliKept *kept, guint serial)
{
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    AiCliKept *unwanted = kept;

    g_mutex_lock(&priv->children_lock);
    if (!priv->disposed && priv->keep_skip != NULL &&
        priv->turn_serial == serial)
    {
        unwanted = priv->kept;
        priv->kept = kept;
    }
    g_mutex_unlock(&priv->children_lock);

    if (unwanted == NULL)
        return;
    if (ai_cli_kept_claim(unwanted))
        ai_cli_kept_let_go(unwanted);
    ai_cli_kept_unref(unwanted);
}

GSubprocess *
ai_cli_client_spawn(
    AiCliClient          *self,
    const gchar * const  *argv,
    GSubprocessFlags      flags,
    GError              **error
){
    AiCliClientClass *klass;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(argv != NULL, NULL);

    if (!argv_fits_in_an_exec(argv, error))
        return NULL;
    if (!ai_cli_client_check_tools_internal(self, error))
        return NULL;

    klass = AI_CLI_CLIENT_GET_CLASS(self);
    g_return_val_if_fail(klass->spawn != NULL, NULL);

    /*
     * Another process is about to carry the conversation on, and a kept
     * one would never hear what is said in it.
     */
    ai_cli_client_end_kept_process(self);

    {
        GSubprocess *proc;
        gint64 began = ai_wire_clock();

        proc = klass->spawn(self, argv, flags, error);
        ai_wire_spawned(G_OBJECT(self), proc, argv, began);
        if (proc != NULL)
            cli_client_track(self, proc);
        return proc;
    }
}

/*
 * Default parse_stream_events: delegate to the older parse_stream_line and
 * wrap whatever delta it produced in a text event.
 *
 * This is what keeps a subclass that has not been migrated working. It can
 * only ever report text, which is exactly how every CLI wrapper behaved
 * before events existed, so the fallback is a faithful one.
 */
static gboolean
ai_cli_client_real_parse_stream_events(
    AiCliClient  *self,
    const gchar  *line,
    AiResponse   *response,
    GPtrArray    *out_events,
    GError      **error
){
    AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(self);
    g_autofree gchar *delta_text = NULL;

    if (klass->parse_stream_line == NULL)
    {
        return TRUE;
    }

    if (!klass->parse_stream_line(self, line, response, &delta_text, error))
    {
        return FALSE;
    }

    if (delta_text != NULL && delta_text[0] != '\0')
    {
        g_ptr_array_add(out_events, ai_event_new_text_delta(delta_text));
    }

    return TRUE;
}

/*
 * State for one streaming run.
 *
 * This used to be duplicated, near-verbatim, in the claude-code, opencode
 * and grok-build clients. They had already drifted: only grok-build failed
 * the task on a mid-stream parse error, and none of the three enforced
 * "process-timeout-ms" the way the synchronous path does. Both behaviours
 * are now uniform because there is only one copy left.
 */
typedef struct
{
    AiCliClient      *client;
    GTask            *task;
    GSubprocess      *subprocess;
    GDataInputStream *data_stream;
    GCancellable     *cancellable;
    AiResponse       *response;
    GString          *accumulated_text;

    /*
     * How many text blocks this run has closed of its own accord.
     *
     * The accumulator used to be one string for a whole turn, so a
     * model that wrote a preamble, called tools, and then wrote the
     * answer produced one content block holding both -- concatenated
     * with nothing between them, because ai_response_get_text()'s
     * newline goes *between* blocks and there was only ever one.  The
     * operator saw "...before confirming.Yes. Live session..." and asked
     * whether it should have been two messages.  It should.
     *
     * Counted rather than flagged because stream_run_complete() needs to
     * tell "this run assembled the text" from "the parser assembled the
     * response itself", and the existing test for that is whether any
     * content block exists -- which is true either way once one has been
     * flushed here.
     */
    guint             text_blocks_added;

    gboolean          stream_started;
    gboolean          start_published;
    gboolean          finished;

    /*
     * Whether a read_line_async is outstanding, which decides who frees
     * this. The deadline can complete the task while a read is still in
     * flight; freeing here would leave that read's callback holding a
     * dangling pointer, so it is left to the callback instead.
     */
    gboolean          read_pending;
    gboolean          stderr_pending;
    gboolean          wait_pending;
    gboolean          write_pending;
    gsize             stdin_offset;
    gsize             stdin_length;
    gboolean          stdout_eof;
    gboolean          process_exited;
    GString          *stderr_text;
    GCancellable     *io_cancellable;
    gulong            cancel_id;

    gchar            *stdin_data;
    GSource          *timeout_source;   /* owned; NULL when none is armed */

    /*
     * Armed when the CLI exits with a pipe still open, and what it found:
     * see on_stream_drain_timeout().
     */
    GSource          *drain_source;     /* owned; NULL when none is armed */
    gboolean          drain_over;

    /*
     * Set when the class can steer: stdin stays open after the prompt and
     * the channel owns it.  See ai-cli-steer-private.h.
     */
    gboolean           steerable;
    AiCliSteerChannel *steer;

    /*
     * Background work the CLI left open at the end of a turn.
     *
     * Armed by the parser through ai_cli_stream_await_background() when a
     * `result` arrives while work the CLI started is still running, and
     * disarmed when the last of it reports back.  On expiry the run stops
     * waiting: see on_stream_background_timeout().  @background_what is
     * the parser's own description of the work, for the note.
     */
    GSource          *background_source;   /* owned; NULL when none is armed */
    gchar            *background_what;
    guint             background_open;

    /* The fork this run made, if fork-session was on when it started. */
    AiCliForkTurn    *fork_turn;

    /*
     * Why the run fails however it ends, when the parser knows: set
     * through ai_cli_stream_set_failure().  NULL for none.
     */
    GError           *parser_failure;

    /*
     * The answer, held from stream_run_finish_once() until the run has
     * nothing outstanding (stream_run_maybe_free()).  Exactly one is set
     * once @finished is.
     */
    AiResponse       *answer_response;
    GError           *answer_error;

    /*
     * Keeping the process for the next turn (ai_cli_client_keep_process()).
     *
     * @keep_key is what it was started with, NULL once it is not to be
     * kept.  @kept_session is the conversation it holds, set when the
     * parser says the turn is over and cleared if another begins in the
     * same run.  @parking is set when the run ends by keeping the process
     * rather than by waiting for it to exit.
     */
    gchar            *keep_key;
    guint             env_epoch;
    gchar            *kept_session;
    guint             turn_serial;
    gboolean          parsing;
    gboolean          parking;

    /*
     * Set when this run was given a kept process.  Until it has taken our
     * prompt (@prompt_taken) nothing it writes is ours, and if it turns
     * out to be dead the turn starts over in a new one, from @cold_argv.
     */
    gboolean          reused;
    gboolean          prompt_taken;
    gchar           **cold_argv;

    /*
     * For a protocol whose opening a kept process has behind it
     * (ai_cli_client_set_warm_start()): the line a new process needs, and
     * how long the kept one has to answer at all.
     */
    gchar            *cold_stdin;
    AiCliColdInput    cold_input;
    GSource          *warm_source;   /* owned; NULL when none is armed */

    /*
     * Waiting for a person (ai_cli_steer_channel_ask()).  The deadline
     * and the background wait measure the CLI, which is doing nothing
     * while somebody reads what it asked, so both stop: what each had
     * left is kept here in microseconds, -1 when it was not running.
     * @holds keeps the run while it is emitting signals: a handler may
     * run a loop of its own, in which the run can end.
     */
    gboolean          waiting;
    gint64            timeout_left;
    gint64            background_left;
    guint             holds;
} StreamRun;

/*
 * The run whose line is being parsed on this thread, for the parser.
 *
 * A parser is handed a line and a response, never the run, and the vfunc
 * is public API that cannot grow a parameter.  The steer channel already
 * reaches its parser this way (ai_cli_steer_current()); this is the same
 * shape for the run itself.  Set only around the parse call, so a parser
 * called from anywhere else -- the synchronous path, a test feeding it
 * lines -- finds NULL and the calls that use it do nothing.
 */
static GPrivate current_stream_run;

static void stream_run_read_next(StreamRun *run);
static void stream_run_complete(StreamRun *run);
static void stream_run_maybe_complete(StreamRun *run);
static gboolean stream_run_park(StreamRun *run);
static gboolean stream_run_start_over(StreamRun *run);

static void
stream_run_disarm_warm(StreamRun *run)
{
    if (run->warm_source == NULL)
        return;
    g_source_destroy(run->warm_source);
    g_clear_pointer(&run->warm_source, g_source_unref);
}

/*
 * Closes the text block that is open, if there is one.
 *
 * A tool call is a boundary between two things the model wrote, not a
 * gap inside one -- so the text before it is finished and the text after
 * it has not started.  Emitting them as separate content blocks is what
 * lets a consumer deliver them as separate messages; joining them with a
 * newline would still be one paragraph.
 */
static void
stream_run_flush_text(StreamRun *run)
{
    g_autoptr(AiTextContent) content = NULL;

    if (run->response == NULL || run->accumulated_text->len == 0)
    {
        return;
    }

    content = ai_text_content_new(run->accumulated_text->str);
    ai_response_add_content_block(run->response,
        (AiContentBlock *)g_steal_pointer(&content));

    run->text_blocks_added++;
    g_string_truncate(run->accumulated_text, 0);
}

static void
stream_run_free(StreamRun *run)
{
    /*
     * g_source_destroy() on the source we hold, not g_source_remove() on
     * an id.  The deadline is attached to the *thread-default* context --
     * deliberately, so a caller driving a nested loop on a private one
     * still sees it -- and g_source_remove() searches only the global
     * default.  Ids are allocated per context and every context starts
     * at 1, so that call could destroy an unrelated source on the global
     * default *and* leave this deadline armed on freed memory: the
     * callback then clears run->timeout_source, reads run->client and
     * force-exits run->subprocess, all after the free.  When the ids did
     * not collide it criticaled instead, which is fatal under
     * G_DEBUG=fatal-warnings.
     *
     * ai-claude-tmux-client.c already used g_source_destroy() and said
     * why; the rule existed at one call site and not at its neighbour.
     */
    if (run->timeout_source != NULL)
    {
        g_source_destroy(run->timeout_source);
        g_clear_pointer(&run->timeout_source, g_source_unref);
    }

    /* The same rule for the background wait, for the same reason. */
    if (run->background_source != NULL)
    {
        g_source_destroy(run->background_source);
        g_clear_pointer(&run->background_source, g_source_unref);
    }
    if (run->drain_source != NULL)
    {
        g_source_destroy(run->drain_source);
        g_clear_pointer(&run->drain_source, g_source_unref);
    }
    g_clear_error(&run->parser_failure);
    g_clear_error(&run->answer_error);
    g_clear_object(&run->answer_response);
    g_clear_pointer(&run->background_what, g_free);

    if (run->cancel_id != 0)
        g_cancellable_disconnect(run->cancellable, run->cancel_id);
    g_clear_object(&run->io_cancellable);
    if (run->stderr_text != NULL) g_string_free(run->stderr_text, TRUE);
    g_clear_object(&run->task);
    /* Never answered is not a success: put the original session back. */
    if (run->fork_turn != NULL)
        ai_cli_client_fork_turn_end(run->client, g_steal_pointer(&run->fork_turn), NULL);
    g_clear_object(&run->client);
    g_clear_object(&run->subprocess);
    g_clear_object(&run->data_stream);
    g_clear_object(&run->cancellable);
    g_clear_object(&run->response);
    g_clear_pointer(&run->stdin_data, g_free);
    g_free(run->keep_key);
    g_free(run->kept_session);
    g_strfreev(run->cold_argv);
    g_free(run->cold_stdin);
    stream_run_disarm_warm(run);
    g_clear_pointer(&run->steer, ai_cli_steer_channel_unref);

    if (run->accumulated_text != NULL)
    {
        g_string_free(run->accumulated_text, TRUE);
    }

    g_slice_free(StreamRun, run);
}

/*
 * Answers the task and frees the run once it is finished and nothing it
 * started is outstanding.
 *
 * The task used to be answered in stream_run_finish_once(), at once.  A
 * run that failed -- a cancel above all -- then had its stdout and
 * stderr reads and the child's wait still in flight, cancelled; their
 * callbacks free the run, and they are dispatched on the context the
 * run was started on.  A caller driving a private context for the turn
 * (libreclaw's streamed turns do, on a worker) quits it when the answer
 * comes and never iterates it again, so every failed streamed run
 * leaked with that context: the run, its streams, its response and its
 * subprocess (VENTURE #888).  Answered here, the caller hears only once
 * the run has unwound, and whatever it does with its context afterwards
 * costs nothing.  A cancelled read or wait completes on the next
 * iteration, so a failure is answered within a few dispatches.
 */
static void
stream_run_maybe_free(StreamRun *run)
{
    GTask *task;

    if (!run->finished || run->read_pending || run->stderr_pending ||
        run->wait_pending || run->write_pending || run->holds > 0)
        return;

    /* Nothing is reading or writing it now, and the caller may well
     * start the next turn from its callback. */
    if (run->parking)
    {
        AiCliClientPrivate *priv =
            ai_cli_client_get_instance_private(run->client);

        cli_client_store_kept(run->client,
                              ai_cli_kept_new(run->subprocess,
                                              run->data_stream, run->keep_key,
                                              run->kept_session,
                                              priv->keep_idle_ms),
                              run->turn_serial);
    }

    task = g_steal_pointer(&run->task);
    if (task != NULL)
    {
        if (run->answer_error != NULL)
            g_task_return_error(task, g_steal_pointer(&run->answer_error));
        else
            g_task_return_pointer(task,
                                  g_steal_pointer(&run->answer_response),
                                  g_object_unref);
    }

    stream_run_free(run);
    g_clear_object(&task);
}

/*
 * Complete the task exactly once.
 *
 * The deadline, a read error and EOF can all reach for the task, and racing
 * them would return it twice. Taking @error means the caller can hand over a
 * failure without also having to remember to free it.
 *
 * Freeing is conditional on there being no outstanding read. The deadline
 * fires while one is always in flight -- that is what it is waiting on --
 * and force-exiting the child makes that read complete with EOF moments
 * later. Freeing here would hand that callback a dangling pointer, so the
 * callback frees instead, having seen @finished already set.
 */
static void
stream_run_finish_once(
    StreamRun  *run,
    AiResponse *response,
    GError     *error
){
    if (run->finished)
    {
        g_clear_error(&error);
        g_clear_object(&response);
        return;
    }

    run->finished = TRUE;
    stream_run_disarm_warm(run);
    ai_wire_stream_over(G_OBJECT(run->client), error);

    /*
     * Nothing is waited for once the task is answered.  Destroyed here
     * rather than left to stream_run_free(), which may be a read
     * callback away: the wait must not fire into a finished run.
     */
    if (run->background_source != NULL)
    {
        g_source_destroy(run->background_source);
        g_clear_pointer(&run->background_source, g_source_unref);
    }
    if (run->drain_source != NULL)
    {
        g_source_destroy(run->drain_source);
        g_clear_pointer(&run->drain_source, g_source_unref);
    }

    /* Its output is not at an end, so the reads on it are called off. */
    if (run->parking)
    {
        ai_cli_steer_channel_detach_input(run->steer);
        g_cancellable_cancel(run->io_cancellable);
    }

    /* Whatever was steered in and never answered is answered now. */
    if (run->steer != NULL)
        ai_cli_steer_channel_end(run->steer);

    /* Stopped here, walked and signalled on a worker: this runs on the
     * caller's main context, which must not read /proc (#295). */
    if (error != NULL)
    {
        ai_cli_client_note_failed_usage(run->client, run->response);
        g_cancellable_cancel(run->io_cancellable);
        ai_subprocess_kill_tree_async(run->subprocess,
                                      AI_SUBPROCESS_TREE_GRACE_MS);
    }

    /*
     * Settled before the task is answered, so the caller's callback
     * already sees the session id and fork-session the turn left.
     */
    ai_cli_client_fork_turn_end(run->client, run->fork_turn,
                                error == NULL ? response : NULL);
    run->fork_turn = NULL;

    /* Nor is the deadline: the run is over, whatever is left of it */
    if (run->timeout_source != NULL)
    {
        g_source_destroy(run->timeout_source);
        g_clear_pointer(&run->timeout_source, g_source_unref);
    }

    /* Held until the run has unwound: see stream_run_maybe_free(). */
    if (error != NULL)
    {
        run->answer_error = error;
        g_clear_object(&response);
    }
    else
    {
        run->answer_response = response;
    }

    stream_run_maybe_free(run);
}

/*
 * Fails the run with the parser's failure, if it recorded one.  It
 * outranks the exit status, a result line and the parser's later errors:
 * those are what the failure looks like from outside.
 *
 * Returns: %TRUE when the run was finished here; @run may then be freed.
 */
static gboolean
stream_run_finish_parser_failure(StreamRun *run)
{
    if (run->parser_failure == NULL)
        return FALSE;

    stream_run_finish_once(run, NULL,
                           g_steal_pointer(&run->parser_failure));
    return TRUE;
}

/*
 * The wall-clock deadline for one streaming run.
 *
 * The synchronous path has always enforced "process-timeout-ms"; the three
 * streaming readers never did, so a CLI blocked on a half-open connection
 * would hold the stream open indefinitely. The child, and everything it
 * started, is killed so it cannot outlive the task that was waiting on it.
 */
static gboolean
on_stream_timeout(gpointer user_data)
{
    StreamRun *run = user_data;
    GError *error;

    /*
     * The source removes itself on return, so drop our reference rather
     * than leaving stream_run_free() to destroy a finished one.
     */
    g_clear_pointer(&run->timeout_source, g_source_unref);

    error = g_error_new(AI_ERROR, AI_ERROR_TIMEOUT,
                        "CLI process exceeded its %d ms deadline",
                        ai_cli_client_get_process_timeout_ms(run->client));

    /* Failing the run stops the CLI and everything it started. */
    stream_run_finish_once(run, NULL, error);

    return G_SOURCE_REMOVE;
}

/* Stops a held timer, keeping what it had left; -1 when none was armed. */
static gint64
stream_run_pause_source(GSource **source)
{
    gint64 left;

    if (*source == NULL)
        return -1;
    left = MAX(g_source_get_ready_time(*source) - g_get_monotonic_time(), 0);
    g_source_destroy(*source);
    g_clear_pointer(source, g_source_unref);
    return left;
}

/* Arms it again for what it had left, on the context this runs on. */
static void
stream_run_resume_source(
    StreamRun   *run,
    GSource    **source,
    gint64       left,
    GSourceFunc  func
){
    if (left < 0 || *source != NULL)
        return;
    *source = g_timeout_source_new((guint)MIN(left / 1000 + 1, G_MAXINT));
    g_source_set_callback(*source, func, run, NULL);
    g_source_attach(*source, g_main_context_get_thread_default());
}

static gboolean on_stream_background_timeout(gpointer user_data);

/* The run began, or stopped, waiting for a person to answer. */
static void
on_stream_asks_waiting(gboolean waiting, gpointer user_data)
{
    StreamRun *run = user_data;

    if (run->finished || run->waiting == waiting)
        return;
    run->waiting = waiting;
    if (waiting)
    {
        run->timeout_left = stream_run_pause_source(&run->timeout_source);
        run->background_left = stream_run_pause_source(&run->background_source);
        return;
    }
    stream_run_resume_source(run, &run->timeout_source, run->timeout_left,
                             on_stream_timeout);
    stream_run_resume_source(run, &run->background_source,
                             run->background_left,
                             on_stream_background_timeout);
}

/*
 * Turn one parsed event into the side effects a subscriber expects.
 *
 * Every event goes out on ::event. Text, tool use and the stream boundaries
 * additionally fire the older signals, so code written against "delta"
 * keeps working -- and "tool-use", which was declared on both AiCliClient
 * and AiStreamable but emitted by nothing, finally fires.
 */
static void
stream_run_dispatch_event(
    StreamRun *run,
    AiEvent   *event
){
    AiEventKind kind = ai_event_get_kind(event);
    const gchar *text;
    gboolean publish;

    /* Every stream says that it began, once, before it says anything else. */
    if (!run->start_published && kind != AI_EVENT_STREAM_START)
    {
        g_autoptr(AiEvent) start = ai_event_new(AI_EVENT_STREAM_START);

        ai_event_source_emit(AI_EVENT_SOURCE(run->client), start);
    }
    publish = !run->start_published || kind != AI_EVENT_STREAM_START;
    run->start_published = TRUE;

    if (!run->stream_started &&
        (kind == AI_EVENT_TEXT_DELTA || kind == AI_EVENT_STREAM_START))
    {
        run->stream_started = TRUE;
        g_signal_emit(run->client, signals[SIGNAL_STREAM_START], 0);
    }

    if (publish)
        ai_event_source_emit(AI_EVENT_SOURCE(run->client), event);

    switch (kind)
    {
        case AI_EVENT_TEXT_DELTA:
            text = ai_event_get_text(event);

            if (text != NULL && text[0] != '\0')
            {
                g_string_append(run->accumulated_text, text);
                g_signal_emit(run->client, signals[SIGNAL_DELTA], 0, text);
            }
            break;

        case AI_EVENT_TOOL_STARTED:
            /*
             * Only for backends that have been shown to carry their
             * whole answer in the deltas.  A backend whose parser
             * assembles the response from a final envelope -- a
             * "result" line, say -- would find content blocks already
             * present and skip its own, silently swapping what it
             * reports for whatever the deltas happened to contain.  So
             * this is opted into per client rather than turned on for
             * five backends nobody has run.
             */
            if (ai_cli_client_get_splits_text_at_tool_use(run->client))
            {
                stream_run_flush_text(run);
            }

            if (ai_event_get_tool_use(event) != NULL)
            {
                g_signal_emit(run->client, signals[SIGNAL_TOOL_USE], 0,
                              ai_event_get_tool_use(event));
            }
            break;

        case AI_EVENT_DRAFT_REFUSED:
            /*
             * The deltas so far are a refused draft.  Dropped as soon as
             * it is refused, not at the result line: a run that ends with
             * no result flushes what is held here into the reply.
             */
            g_string_truncate(run->accumulated_text, 0);
            break;

        default:
            break;
    }
}

/*
 * EOF: the child closed stdout, so the turn is over.
 *
 * The accumulated text becomes a content block only when the parser did not
 * already add one. A parser that assembled the response itself -- from a
 * "result" envelope, say -- must not have the deltas appended a second time.
 */
static void
stream_run_complete(StreamRun *run)
{
    g_autoptr(AiEvent) end_event = NULL;

    if (stream_run_finish_parser_failure(run))
        return;

    if (run->response == NULL)
    {
        stream_run_finish_once(run, NULL,
            g_error_new_literal(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
                                "Stream ended without a valid response"));
        return;
    }

    /*
     * The tail.
     *
     * The original test was "no content block yet", which keeps a parser
     * that assembled the response itself from having the deltas appended
     * a second time.  That is still the rule -- and it is now wrong on
     * its own, because a flush at a tool boundary has already added one:
     * without the first clause the text written *after* the last tool
     * call would be dropped, which is a worse failure than the one this
     * commit is fixing.
     */
    if (run->accumulated_text->len > 0 &&
        (run->text_blocks_added > 0 ||
         ai_response_get_content_blocks(run->response) == NULL))
    {
        stream_run_flush_text(run);
    }

    end_event = ai_event_new(AI_EVENT_STREAM_END);
    ai_event_source_emit(AI_EVENT_SOURCE(run->client), end_event);

    g_signal_emit(run->client, signals[SIGNAL_STREAM_END], 0, run->response);

    stream_run_finish_once(run, g_object_ref(run->response), NULL);
}

/*
 * ai_cli_stream_append_turn_text:
 * @response: the run's response
 * @text: (nullable): the text one later turn of the run ended with
 *
 * Adds the text of a turn after the first in the same run to @response.
 *
 * Appended to the last text block, after a blank line, rather than added
 * as a block of its own.  A consumer that delivers each block as its own
 * message (libreclaw does) would otherwise deliver the earlier turn as
 * one reply and the later turn as another -- and a consumer that treats
 * a reply as the answer to a task, as clawtilla does, would settle the
 * task on the first and drop the second, which is the report.  One run
 * is one answer to whoever is waiting on it.
 */
void
ai_cli_stream_append_turn_text(
    AiResponse  *response,
    const gchar *text
){
    AiTextContent *last = NULL;
    GList *l;

    g_return_if_fail(AI_IS_RESPONSE(response));

    if (text == NULL || text[0] == '\0')
        return;

    for (l = ai_response_get_content_blocks(response); l != NULL; l = l->next)
    {
        if (AI_IS_TEXT_CONTENT(l->data))
            last = AI_TEXT_CONTENT(l->data);
    }

    if (last != NULL &&
        ai_text_content_get_text(last) != NULL &&
        ai_text_content_get_text(last)[0] != '\0')
    {
        g_autofree gchar *joined = g_strconcat(ai_text_content_get_text(last),
                                               "\n\n", text, NULL);

        ai_text_content_set_text(last, joined);
    }
    else if (last != NULL)
    {
        ai_text_content_set_text(last, text);
    }
    else
    {
        g_autoptr(AiTextContent) content = ai_text_content_new(text);

        ai_response_add_content_block(response,
            (AiContentBlock *)g_steal_pointer(&content));
    }
}

/*
 * Adds @note to @response and returns the event that carries it, for
 * whoever dispatches the run's events.
 */
static AiEvent *
note_abandoned_background(AiResponse *response, const gchar *note)
{
    g_message("ai-cli: %s", note);

    ai_cli_stream_append_turn_text(response, note);

    return ai_event_new_background_abandoned(note);
}

/*
 * The CLI ended a turn with background work open, and it has run for
 * #AiCliClient:background-wait-ms without reporting back.
 *
 * The run stops waiting.  The child is killed, and with it the work it
 * left running -- the CLI is only alive to run the turn that work would
 * have started, nothing is reading for that any more, and the work left
 * to itself would keep whatever it holds, a test lock for one, with
 * nobody to read its result -- and the run ends *successfully* with what
 * it has, plus a note naming the work and where it was writing.
 * Failing it instead would throw away the turn that did finish, which is
 * the only answer there is; leaving it to run is the bug this exists to
 * bound.  The note and the event are what tell
 * the caller the answer is incomplete.
 */
static gboolean
on_stream_background_timeout(gpointer user_data)
{
    StreamRun *run = user_data;
    g_autofree gchar *note = NULL;
    g_autoptr(AiEvent) event = NULL;
    gint wait_ms;

    g_clear_pointer(&run->background_source, g_source_unref);

    if (run->finished)
        return G_SOURCE_REMOVE;

    wait_ms = ai_cli_client_get_background_wait_ms(run->client);

    note = g_strdup_printf(
        "[ai-glib] This turn ended with %u background task%s still "
        "running: %s. Waited %d %s for %s to finish, then stopped the CLI "
        "and everything it started; %s result%s never delivered.",
        run->background_open, run->background_open == 1 ? "" : "s",
        run->background_what != NULL ? run->background_what : "(unnamed)",
        wait_ms >= 1000 ? wait_ms / 1000 : wait_ms,
        wait_ms >= 1000 ? "s" : "ms",
        run->background_open == 1 ? "it" : "them",
        run->background_open == 1 ? "its" : "their",
        run->background_open == 1 ? " was" : "s were");

    event = note_abandoned_background(run->response, note);
    stream_run_dispatch_event(run, event);

    g_cancellable_cancel(run->io_cancellable);
    ai_subprocess_kill_tree_async(run->subprocess, AI_SUBPROCESS_TREE_GRACE_MS);

    stream_run_complete(run);

    return G_SOURCE_REMOVE;
}

/*
 * ai_cli_stream_set_failure:
 * @error: (transfer none): why the run being parsed has failed
 *
 * For a stream parser that learns from a line that the run has failed in
 * a way its ending will not show: claude-code's session limit is an
 * assistant line, followed by an ordinary exit or a generic failed
 * result.  The parser goes on reading; when the run ends it fails with a
 * copy of @error, whatever the exit status or any result line says.  A
 * later call replaces an earlier one.  Called from anywhere but a
 * streamed run's parse, it does nothing.
 */
void
ai_cli_stream_set_failure(const GError *error)
{
    StreamRun *run = g_private_get(&current_stream_run);

    g_return_if_fail(error != NULL);

    if (run == NULL || run->finished)
        return;

    g_clear_error(&run->parser_failure);
    run->parser_failure = g_error_copy(error);
}

/*
 * ai_cli_stream_await_background:
 * @n_open: how many background tasks the CLI still has open; 0 for none
 * @what: (nullable): a description of them, for the note on expiry
 *
 * For a stream parser, at a turn boundary: the CLI ended a turn with
 * @n_open pieces of background work still running, so the run should
 * keep reading -- the CLI will run another turn when they finish -- but
 * for no longer than #AiCliClient:background-wait-ms.  0 disarms the
 * wait: the work reported back.
 *
 * The bound runs from the first boundary that left work open and is not
 * extended by later ones, so a CLI that keeps starting work cannot hold
 * the session past it.  Called from anywhere but a streamed run's parse,
 * it does nothing.
 */
void
ai_cli_stream_await_background(
    guint        n_open,
    const gchar *what
){
    StreamRun *run = g_private_get(&current_stream_run);
    gint wait_ms;

    if (run == NULL || run->finished)
        return;

    if (n_open == 0)
    {
        if (run->background_source != NULL)
        {
            g_source_destroy(run->background_source);
            g_clear_pointer(&run->background_source, g_source_unref);
        }

        run->background_left = -1;
        g_clear_pointer(&run->background_what, g_free);
        run->background_open = 0;
        return;
    }

    g_free(run->background_what);
    run->background_what = g_strdup(what);
    run->background_open = n_open;

    if (run->background_source != NULL)
        return;

    wait_ms = ai_cli_client_get_background_wait_ms(run->client);

    if (wait_ms <= 0)
        return;

    /* It starts once the person has answered. */
    if (run->waiting)
    {
        if (run->background_left < 0)
            run->background_left = (gint64)wait_ms * 1000;
        return;
    }

    /* The thread-default context, for the reason the deadline gives. */
    run->background_source = g_timeout_source_new(wait_ms);
    g_source_set_callback(run->background_source,
                          on_stream_background_timeout, run, NULL);
    g_source_attach(run->background_source,
                    g_main_context_get_thread_default());
}

/*
 * ai_cli_stream_end_without_background:
 * @reason: the CLI's own account of the work it stopped waiting for
 * @out_events: the events of the line being parsed
 *
 * For the stream parser of a CLI that bounds the wait itself: it ended
 * the run at #AiCliClient:background-wait-ms with work still open.  The
 * text streamed so far becomes the answer, with a note that quotes
 * @reason, and %AI_EVENT_BACKGROUND_ABANDONED is added to @out_events.
 *
 * Returns: %FALSE when there is no answer to keep: the run has written no
 * text, or this is not a streamed run's parse
 */
gboolean
ai_cli_stream_end_without_background(
    const gchar *reason,
    GPtrArray   *out_events
){
    StreamRun *run = g_private_get(&current_stream_run);
    g_autofree gchar *text = NULL;
    g_autofree gchar *note = NULL;

    if (run == NULL || run->finished)
        return FALSE;

    stream_run_flush_text(run);
    text = ai_response_get_text(run->response);
    if (text == NULL || text[0] == '\0')
        return FALSE;

    note = g_strdup_printf(
        "[ai-glib] This turn ended with background work still running: %s. "
        "Its result was never delivered.", reason);
    g_ptr_array_add(out_events,
                    note_abandoned_background(run->response, note));

    return TRUE;
}

/* Goes back to ending the run when its process exits. */
static void
stream_run_release_process(StreamRun *run)
{
    if (run->keep_key == NULL)
        return;

    g_clear_pointer(&run->keep_key, g_free);
    if (run->steer != NULL)
        ai_cli_steer_channel_hold_input(run->steer, NULL, NULL);
}

/* The steer channel has nothing left to say. */
static void
on_stream_input_drained(gpointer data)
{
    /* During a parse, the events of the line come first. */
    if (!((StreamRun *)data)->parsing)
        stream_run_park(data);
}

/*
 * Ends the run and keeps its process, if the turn is over and nothing is
 * left to say to it.  @run may be freed when this returns %TRUE.
 */
static gboolean
stream_run_park(StreamRun *run)
{
    if (run->finished || run->keep_key == NULL || run->kept_session == NULL ||
        run->parser_failure != NULL || run->steer == NULL ||
        !ai_cli_steer_channel_is_drained(run->steer))
        return FALSE;

    run->parking = TRUE;
    stream_run_complete(run);

    return TRUE;
}

/*
 * ai_cli_stream_note_prompt:
 * @uuid: (nullable): the id the CLI says it has just taken
 *
 * For a stream parser: the CLI read a line of ours from its stdin.  When
 * it is this run's prompt, what follows is this turn's.
 */
void
ai_cli_stream_note_prompt(const gchar *uuid)
{
    StreamRun *run = g_private_get(&current_stream_run);
    g_autofree gchar *quoted = NULL;

    if (run == NULL || run->stdin_data == NULL || uuid == NULL ||
        uuid[0] == '\0')
        return;

    /* In a JSON line a bare quote is never part of what somebody wrote. */
    quoted = g_strdup_printf("\"%s\"", uuid);
    if (strstr(run->stdin_data, quoted) != NULL)
        run->prompt_taken = TRUE;
}

gboolean
ai_cli_client_warm_internal(AiCliClient *self)
{
    StreamRun *run = g_private_get(&current_stream_run);

    return run != NULL && run->client == self && run->reused;
}

void
ai_cli_stream_prompt_taken(void)
{
    StreamRun *run = g_private_get(&current_stream_run);

    if (run == NULL || run->finished)
        return;
    run->prompt_taken = TRUE;
    stream_run_disarm_warm(run);
}

/* The kept process has not said a word to the one thing it was asked. */
static gboolean
on_stream_warm_timeout(gpointer user_data)
{
    StreamRun *run = user_data;

    g_clear_pointer(&run->warm_source, g_source_unref);
    stream_run_start_over(run);
    return G_SOURCE_REMOVE;
}

/*
 * ai_cli_stream_is_stale:
 *
 * For a stream parser: whether the process was kept from an earlier turn
 * and has yet to take this one's prompt.  A reply or a result read now is
 * left over from before, and must not become this turn's answer.
 */
gboolean
ai_cli_stream_is_stale(void)
{
    StreamRun *run = g_private_get(&current_stream_run);

    return run != NULL && run->reused && !run->prompt_taken;
}

/*
 * ai_cli_stream_turn_over:
 * @over: whether the CLI has nothing more to do until it is told
 *
 * For a stream parser, at a turn boundary and before it settles the steer
 * channel: %TRUE when the turn ended, so a process that is being kept may
 * be; %FALSE when another turn has begun in the same run.
 */
void
ai_cli_stream_turn_over(gboolean over)
{
    StreamRun *run = g_private_get(&current_stream_run);
    const gchar *session_id;

    if (run == NULL || run->finished || run->keep_key == NULL)
        return;

    g_clear_pointer(&run->kept_session, g_free);
    if (!over)
        return;

    /*
     * A CLI that never said it took the prompt would leave the next turn
     * no way to tell its own output from what is left of this one's, and
     * one with no session cannot be matched to it.
     */
    session_id = ai_cli_client_get_session_id(run->client);
    if (!run->prompt_taken || session_id == NULL || session_id[0] == '\0')
        stream_run_release_process(run);
    else
        run->kept_session = g_strdup(session_id);
}

/*
 * ai_cli_stream_release_process:
 *
 * For a stream parser: do not keep this run's process.  A CLI with
 * background work open will run a turn of its own when that is done, and
 * between turns nobody is reading.
 */
void
ai_cli_stream_release_process(void)
{
    StreamRun *run = g_private_get(&current_stream_run);

    if (run != NULL && !run->finished)
        stream_run_release_process(run);
}

/*
 * cli_line_show_nuls:
 *
 * JSON can say NUL ("\\u0000") in the middle of a string, and every string
 * here ends at the first one: a person would be asked about the part in
 * front of it and the CLI would run all of it.  So the escape becomes the
 * one of U+2400, the picture of a NUL, which is as long.
 */
static void
cli_line_show_nuls(gchar *line)
{
    gchar *p = line;

    while ((p = strchr(p, '\\')) != NULL)
    {
        if (strncmp(p, "\\u0000", 6) == 0)
        {
            p[2] = '2';
            p[3] = '4';
        }
        /* The escaped character is passed over, a backslash included. */
        p += p[1] != '\0' ? 2 : 1;
    }
}

static void
on_stream_line_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    StreamRun *run = user_data;
    g_autoptr(GPtrArray) events = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;
    AiCliClientClass *klass;
    gboolean (*parse) (AiCliClient *, const gchar *, AiResponse *,
                       GPtrArray *, GError **);
    gsize length;
    guint i;
    gboolean ok;

    (void)source;

    run->read_pending = FALSE;

    /*
     * The task was already completed -- by the deadline, which then killed
     * the child, producing the EOF or error being reported now. This
     * callback is the last thing holding the run, so it does the freeing.
     */
    if (run->finished)
    {
        /* Finish the pending operation even after task completion. */
        line = g_data_input_stream_read_line_finish(run->data_stream, result, NULL, NULL);
        stream_run_maybe_free(run);
        return;
    }

    line = g_data_input_stream_read_line_finish(run->data_stream, result,
                                                &length, &error);

    if (error != NULL)
    {
        if (!stream_run_start_over(run))
            stream_run_finish_once(run, NULL, g_steal_pointer(&error));
        return;
    }

    if (line == NULL)
    {
        run->stdout_eof = TRUE;
        stream_run_maybe_complete(run);
        return;
    }

    events = g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);
    klass = AI_CLI_CLIENT_GET_CLASS(run->client);

    /*
     * NULL is a documented value for this vfunc, so honour it rather than
     * trusting that class_init's default survived: a subclass may clear the
     * slot deliberately to opt back into the text-only contract.
     */
    parse = klass->parse_stream_events != NULL
        ? klass->parse_stream_events
        : ai_cli_client_real_parse_stream_events;

    cli_line_show_nuls(line);

    /* A steerable parser finds its run's channel through this. */
    ai_cli_steer_set_current(run->steer);
    g_private_set(&current_stream_run, run);
    run->parsing = TRUE;
    ok = parse(run->client, line, run->response, events, &error);
    run->parsing = FALSE;
    g_private_set(&current_stream_run, NULL);
    ai_cli_steer_set_current(NULL);

    if (!ok)
    {
        /* A failure already recorded is the reason for this one. */
        if (stream_run_finish_parser_failure(run))
            return;

        /*
         * The CLI reported an error mid-stream. Fail rather than reading on
         * to EOF and returning the empty response that would produce.
         */
        if (error == NULL)
        {
            error = g_error_new_literal(AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
                                        "Failed to parse CLI stream output");
        }

        stream_run_finish_once(run, NULL, g_steal_pointer(&error));
        return;
    }

    for (i = 0; i < events->len; i++)
    {
        stream_run_dispatch_event(run, (AiEvent *)g_ptr_array_index(events, i));
    }

    if (stream_run_park(run))
        return;
    stream_run_read_next(run);

    /*
     * What the line asked, put to somebody only now: the events that came
     * with it are out, and the next line is being read, so a handler that
     * runs a loop of its own still sees the rest of the turn.
     */
    if (run->steer != NULL)
    {
        run->holds++;
        ai_cli_steer_channel_offer(run->steer);
        run->holds--;
        stream_run_maybe_free(run);
    }
}

static void
stream_run_read_next(StreamRun *run)
{
    run->read_pending = TRUE;

    g_data_input_stream_read_line_async(
        run->data_stream,
        G_PRIORITY_DEFAULT,
        run->io_cancellable,
        on_stream_line_read,
        run);
}

/* Drain stderr concurrently, retaining only a bounded diagnostic tail. */
static void stream_run_read_stderr(StreamRun *run);
static void
on_stream_stderr(GObject *source, GAsyncResult *result, gpointer data)
{
    StreamRun *run = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
    gsize size = 0;
    const gchar *text = bytes != NULL ? g_bytes_get_data(bytes, &size) : NULL;
    run->stderr_pending = FALSE;
    if (run->finished) { stream_run_maybe_free(run); return; }
    if (error != NULL) { stream_run_finish_once(run, NULL, g_steal_pointer(&error)); return; }
    if (size > 0)
    {
        ai_wire_stderr(run->subprocess, text, size);
        ai_subprocess_tail_append(run->stderr_text, text, size,
                                  AI_SUBPROCESS_STDERR_TAIL_MAX);
        stream_run_read_stderr(run);
    }
    else stream_run_maybe_complete(run);
}
static void
stream_run_read_stderr(StreamRun *run)
{
    GInputStream *stream = g_subprocess_get_stderr_pipe(run->subprocess);
    if (stream == NULL) return;
    run->stderr_pending = TRUE;
    g_input_stream_read_bytes_async(stream, 4096, G_PRIORITY_DEFAULT,
                                   run->io_cancellable, on_stream_stderr, run);
}
/*
 * The CLI exited AI_SUBPROCESS_DRAIN_GRACE_MS ago and a pipe is still
 * open.  Something it started inherited that pipe -- a server, a wrapper's
 * child -- and may hold it for ever; the CLI itself can write no more, so
 * the run ends with what it said.  What it left running is left alone, as
 * it is when it holds no pipe.
 */
static gboolean
on_stream_drain_timeout(gpointer user_data)
{
    StreamRun *run = user_data;

    g_clear_pointer(&run->drain_source, g_source_unref);

    if (run->finished)
        return G_SOURCE_REMOVE;

    g_debug("ai-cli: the CLI exited and left a process holding its output; "
            "ending the run without waiting for it");

    run->drain_over = TRUE;
    g_cancellable_cancel(run->io_cancellable);
    stream_run_maybe_complete(run);

    return G_SOURCE_REMOVE;
}

/*
 * Bounds what is left to read once the CLI is gone.  Low priority: while
 * anything the CLI wrote is still being read, the reads are dispatched
 * first, so the grace can only end a run that has nothing left to read.
 */
static void
stream_run_arm_drain(StreamRun *run)
{
    if (run->finished || run->drain_source != NULL)
        return;

    run->drain_source = g_timeout_source_new(AI_SUBPROCESS_DRAIN_GRACE_MS);
    g_source_set_priority(run->drain_source, G_PRIORITY_LOW);
    g_source_set_callback(run->drain_source, on_stream_drain_timeout, run,
                          NULL);
    /* The thread-default context, for the reason the deadline gives. */
    g_source_attach(run->drain_source, g_main_context_get_thread_default());
}

static void
on_stream_wait(GObject *source, GAsyncResult *result, gpointer data)
{
    StreamRun *run = data;
    g_autoptr(GError) error = NULL;
    gboolean success = g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
    if (success) ai_wire_exited(G_SUBPROCESS(source), NULL, NULL);
    run->wait_pending = FALSE;
    if (run->finished) { stream_run_maybe_free(run); return; }
    if (!success) { stream_run_finish_once(run, NULL, g_steal_pointer(&error)); return; }
    run->process_exited = TRUE;

    /* Completing frees the run, so the drain is armed only when it waits. */
    if (!run->stdout_eof || run->stderr_pending || run->write_pending)
    {
        stream_run_arm_drain(run);
        return;
    }
    stream_run_maybe_complete(run);
}
/*
 * The error for a streamed run whose CLI failed: "CLI failed (exit N;
 * stderr: <tail>)".  The rolling buffer holds raw bytes; the tail is cut
 * on a character boundary here.
 */
static GError *
stream_run_exit_error(StreamRun *run)
{
    g_autofree gchar *tail = NULL;

    tail = ai_subprocess_utf8_tail(run->stderr_text->str,
                                   (gssize)run->stderr_text->len,
                                   AI_SUBPROCESS_STDERR_TAIL_MAX);

    return ai_cli_client_new_exit_error(run->subprocess,
                                        AI_ERROR_CLI_EXECUTION, tail, NULL);
}

static void
stream_run_maybe_complete(StreamRun *run)
{
    if (!run->drain_over &&
        (!run->stdout_eof || !run->process_exited || run->stderr_pending || run->write_pending))
        return;
    /* A kept process that was dead, or died, before it took the prompt. */
    if (stream_run_start_over(run))
        return;
    /* Ahead of the exit status: see ai_cli_stream_set_failure(). */
    if (stream_run_finish_parser_failure(run))
        return;
    /* Preserve older providers' envelope-authoritative exit semantics. */
    if (AI_CLI_CLIENT_GET_CLASS(run->client)->check_exit_status &&
        !g_subprocess_get_successful(run->subprocess))
    {
        stream_run_finish_once(run, NULL, stream_run_exit_error(run));
        return;
    }
    /*
     * The envelope is authoritative only when there is one.  A parser
     * gives the response its stop reason when it reads the CLI's own end
     * of the turn, so a failed exit without one is a CLI killed or crashed
     * part-way: whatever text it wrote is a piece of an answer, and
     * returning it as the answer let a cut-off turn read as a finished one.
     */
    if (!g_subprocess_get_successful(run->subprocess) &&
        (run->response == NULL ||
         ai_response_get_stop_reason(run->response) == AI_STOP_REASON_NONE))
    {
        stream_run_finish_once(run, NULL, stream_run_exit_error(run));
        return;
    }
    stream_run_complete(run);
}
static void stream_run_write_stdin(StreamRun *run);

/*
 * The prompt could not be written.  A broken pipe is the CLI's doing -- it
 * exited, or closed its stdin, without reading everything -- and says
 * nothing about why, so the run reads on: the exit status, stderr and
 * stdout do say (signed out, over a limit, a bad option), and the
 * synchronous path has always reported those.  Any other failure is ours
 * and ends the run.  Takes @error.
 *
 * Returns: %TRUE if the run was finished here; @run may then be freed
 */
static gboolean
stream_run_input_failed(StreamRun *run, GError *error)
{
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE))
    {
        g_error_free(error);
        return FALSE;
    }

    stream_run_finish_once(run, NULL, error);
    return TRUE;
}

/* The steer channel could not write the prompt; it closes stdin itself. */
static void
on_steer_input_failed(GError *error, gpointer data)
{
    stream_run_input_failed((StreamRun *)data, error);
}

static void
on_stream_stdin(GObject *source, GAsyncResult *result, gpointer data)
{
    StreamRun *run = data;
    g_autoptr(GError) error = NULL;
    gsize written = 0;
    gboolean success = g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, &written, &error);
    run->stdin_offset += written;
    run->write_pending = FALSE;
    if (run->finished) { stream_run_maybe_free(run); return; }
    if (!success)
    {
        if (stream_run_input_failed(run, g_steal_pointer(&error)))
            return;
        g_output_stream_close(G_OUTPUT_STREAM(source), NULL, NULL);
        stream_run_maybe_complete(run);
        return;
    }
    if (run->stdin_data != NULL && run->stdin_data[run->stdin_offset] != '\0')
    {
        stream_run_write_stdin(run);
        return;
    }
    g_output_stream_close(G_OUTPUT_STREAM(source), NULL, NULL);
    stream_run_maybe_complete(run);
}
static void
stream_run_write_stdin(StreamRun *run)
{
    const gchar *text = run->stdin_data != NULL ? run->stdin_data + run->stdin_offset : "";
    run->write_pending = TRUE;
    /* Unix pipes may be writable for only PIPE_BUF bytes. A larger write
     * can block the main context despite using the asynchronous API. */
    g_output_stream_write_all_async(g_subprocess_get_stdin_pipe(run->subprocess),
        text, MIN(run->stdin_length - run->stdin_offset, 512), G_PRIORITY_DEFAULT,
        run->io_cancellable, on_stream_stdin, run);
}
static void
on_stream_cancelled(GCancellable *cancellable, gpointer data)
{
    (void)cancellable;
    g_cancellable_cancel(G_CANCELLABLE(data));
}

/*
 * Write the prompt into the child and start reading its stdout.
 *
 * The stdin pipe is closed straight after writing: a CLI reading the prompt
 * back through --prompt-file /dev/stdin needs the EOF to know it is
 * complete, and would otherwise wait forever for more.
 */
static void
stream_run_start(StreamRun *run)
{
    GInputStream *stdout_stream;
    GOutputStream *stdin_stream;
    gint timeout_ms;

    stdout_stream = g_subprocess_get_stdout_pipe(run->subprocess);

    if (stdout_stream == NULL)
    {
        stream_run_finish_once(run, NULL,
            g_error_new_literal(AI_ERROR, AI_ERROR_CLI_EXECUTION,
                                "Failed to get subprocess stdout"));
        return;
    }

    /* A kept process comes with its reader, and any line read ahead. */
    if (run->data_stream == NULL)
    {
        stdout_stream = ai_wire_stdout(run->subprocess, stdout_stream);
        run->data_stream = g_data_input_stream_new(stdout_stream);
        g_data_input_stream_set_newline_type(run->data_stream,
                                             G_DATA_STREAM_NEWLINE_TYPE_ANY);
    }

    /*
     * No line-length cap is needed: g_data_input_stream_read_line() doubles
     * its buffer until it finds the newline, and a single assistant message
     * carrying a large content array routinely exceeds the 4 KiB default.
     */

    run->response = ai_response_new("", ai_cli_client_get_model(run->client));
    run->accumulated_text = g_string_new("");

    timeout_ms = ai_cli_client_get_process_timeout_ms(run->client);

    if (timeout_ms > 0)
    {
        /*
         * Attached to the thread-default context, not the global default
         * g_timeout_add() would use: a caller driving this from a nested
         * loop on a private context would never see a global-default timer.
         */
        GSource *source = g_timeout_source_new(timeout_ms);

        g_source_set_callback(source, on_stream_timeout, run, NULL);
        g_source_attach(source, g_main_context_get_thread_default());

        /* The source is kept; see stream_run_free() for why not its id. */
        run->timeout_source = source;
    }

    stream_run_read_next(run);
    stream_run_read_stderr(run);
    run->wait_pending = TRUE;
    g_subprocess_wait_async(run->subprocess, run->io_cancellable, on_stream_wait, run);
    stdin_stream = g_subprocess_get_stdin_pipe(run->subprocess);
    if (stdin_stream != NULL && run->steerable)
    {
        /*
         * Steerable: the channel writes the prompt and keeps the pipe
         * open behind it, and the parser closes it at the end of the turn.
         */
        run->steer = ai_cli_steer_channel_new(run->client, stdin_stream,
                                              run->stdin_data,
                                              on_steer_input_failed, run);
        ai_cli_steer_channel_watch_asks(run->steer, on_stream_asks_waiting,
                                        run);
        if (run->keep_key != NULL)
            ai_cli_steer_channel_hold_input(run->steer,
                                            on_stream_input_drained, run);
    }
    else if (stdin_stream != NULL)
    {
        ai_wire_prompt(run->subprocess, run->stdin_data);
        stream_run_write_stdin(run);
    }
}

/**
 * ai_cli_client_stream_run_async:
 * @self: an #AiCliClient
 * @messages: (element-type AiMessage): the conversation messages
 * @system_prompt: (nullable): system prompt to use
 * @max_tokens: maximum tokens to generate
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the stream ends
 * @user_data: user data for @callback
 *
 * Spawns the CLI in streaming mode and reads its NDJSON output line by line,
 * translating each line through the @parse_stream_events vfunc and
 * publishing the results.
 *
 * This is the whole streaming implementation for a CLI provider. A subclass
 * implements #AiStreamable by forwarding to it:
 *
 * |[<!-- language="C" -->
 * static void
 * my_client_chat_stream_async (AiStreamable *streamable, GList *messages,
 *                              const gchar *system_prompt, gint max_tokens,
 *                              GList *tools, GCancellable *cancellable,
 *                              GAsyncReadyCallback callback, gpointer user_data)
 * {
 *     ai_cli_client_stream_run_async (AI_CLI_CLIENT (streamable), messages,
 *                                     system_prompt, max_tokens,
 *                                     cancellable, callback, user_data);
 * }
 * ]|
 *
 * Along the way it emits #AiEventSource::event for every event, and the
 * older #AiCliClient::delta, ::stream-start, ::stream-end and ::tool-use
 * signals for the ones those cover.
 *
 * The command line is built on the calling thread, but nothing here
 * touches the filesystem there: a file the command line names (a
 * spilled system prompt, an image) is written, and the executable is
 * looked up, on a worker thread before the CLI is spawned.  So the CLI
 * starts on a later iteration of the caller's context, not before this
 * returns (VENTURE #291).
 */
/* Set on a stream task whose run announced ai_cli_steer_starting_begin(). */
#define CLI_STEER_STARTING_KEY "ai-cli-steer-starting"

/* End what ai_cli_client_stream_run_async() began, once. */
static void
stream_starting_end(AiCliClient *self, GTask *task)
{
    if (g_object_get_data(G_OBJECT(task), CLI_STEER_STARTING_KEY) == NULL)
        return;
    g_object_set_data(G_OBJECT(task), CLI_STEER_STARTING_KEY, NULL);
    ai_cli_steer_starting_end(self);
}

/*
 * A run of @subprocess, not started yet.  Takes @task and @stdin_data.
 */
static StreamRun *
stream_run_new(
    AiCliClient *client,
    GTask       *task,
    GSubprocess *subprocess,
    gchar       *stdin_data
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(client);
    GCancellable *cancellable = g_task_get_cancellable(task);
    StreamRun *run = g_slice_new0(StreamRun);

    run->timeout_left = -1;
    run->background_left = -1;
    run->client = g_object_ref(client);
    run->task = task;
    run->subprocess = g_object_ref(subprocess);
    run->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
    run->io_cancellable = g_cancellable_new();
    run->stderr_text = g_string_new(NULL);
    if (cancellable != NULL)
        run->cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(on_stream_cancelled),
                                               g_object_ref(run->io_cancellable), g_object_unref);
    run->stdin_data = stdin_data;
    run->stdin_length = stdin_data != NULL ? strlen(stdin_data) : 0;
    run->steerable = stdin_data != NULL && ai_cli_steer_wants_open_input(client);

    g_mutex_lock(&priv->children_lock);
    run->turn_serial = priv->turn_serial;
    g_mutex_unlock(&priv->children_lock);

    return run;
}

/*
 * The kept process this run was given has gone without taking the prompt
 * -- it crashed since the last turn, or somebody killed it -- so the turn
 * begins again in a new one, which resumes the conversation from the
 * CLI's own record of it.  Nothing is lost and nothing is said twice, so
 * the caller is not told.
 *
 * Returns: %TRUE when a new run has the task; @run may then be freed
 */
static gboolean
stream_run_start_over(StreamRun *run)
{
    g_autoptr(GSubprocess) subprocess = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(AiCliClient) client = NULL;
    StreamRun *next;

    if (run->finished || !run->reused || run->prompt_taken ||
        g_cancellable_is_cancelled(run->cancellable))
        return FALSE;

    g_debug("ai-cli: the process kept from the last turn is gone; "
            "starting another");

    {
        AiCliClientPrivate *priv = ai_cli_client_get_instance_private(run->client);

        if (priv->env_epoch != run->env_epoch)
            g_clear_pointer(&run->keep_key, g_free);
    }

    subprocess = ai_cli_client_spawn(run->client,
                                     (const gchar * const *)run->cold_argv,
                                     G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                     G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    if (subprocess == NULL)
    {
        stream_run_finish_once(run, NULL, g_steal_pointer(&error));
        return TRUE;
    }

    if (run->cold_input != NULL)
    {
        run->cold_input(run->client);
        g_free(run->stdin_data);
        run->stdin_data = g_steal_pointer(&run->cold_stdin);
    }

    /* A steer that arrives between the two runs hears "still starting". */
    client = g_object_ref(run->client);
    ai_cli_steer_starting_begin(client);

    next = stream_run_new(client, g_steal_pointer(&run->task), subprocess,
                          g_steal_pointer(&run->stdin_data));
    next->fork_turn = g_steal_pointer(&run->fork_turn);
    next->keep_key = g_steal_pointer(&run->keep_key);

    /* What is left of the old run unwinds by itself. */
    run->finished = TRUE;
    stream_run_disarm_warm(run);
    if (run->timeout_source != NULL)
    {
        g_source_destroy(run->timeout_source);
        g_clear_pointer(&run->timeout_source, g_source_unref);
    }
    ai_cli_steer_channel_end(run->steer);
    g_cancellable_cancel(run->io_cancellable);
    ai_subprocess_kill_tree_async(run->subprocess, AI_SUBPROCESS_TREE_GRACE_MS);
    stream_run_maybe_free(run);

    stream_run_start(next);
    ai_cli_steer_starting_end(client);

    return TRUE;
}

/*
 * Back on the caller's context with argv and stdin: spawn, and start
 * reading.  The outer task is the one the caller's callback hangs on.
 */
static void
on_stream_prepared(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiCliClient *self = AI_CLI_CLIENT(source);
    GTask *task = user_data;
    CliLaunchPrep *prep;
    AiCliKept *kept = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) subprocess = NULL;
    gchar *stdin_data = NULL;
    gchar *cold_stdin = NULL;
    AiCliColdInput cold_input = NULL;
    StreamRun *run;
    GSubprocessFlags flags;

    argv = ai_cli_client_prepare_launch_finish(self, result, &stdin_data,
                                               &error);
    if (argv == NULL)
    {
        stream_starting_end(self, task);
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
    if (stdin_data != NULL)
    {
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }

    prep = g_task_get_task_data(G_TASK(result));
    if (stdin_data != NULL)
        kept = cli_client_take_kept(self, prep->process_key);

    if (kept != NULL)
    {
        subprocess = g_object_ref(ai_cli_kept_get_subprocess(kept));
        ai_wire_reused(G_OBJECT(self));
    }
    else
        subprocess = ai_cli_client_spawn(self, (const gchar * const *)argv,
                                         flags, &error);
    if (subprocess == NULL)
    {
        stream_starting_end(self, task);
        g_free(stdin_data);
        g_task_return_error(task, g_steal_pointer(&error));
        g_object_unref(task);
        return;
    }

    /* A protocol already open needs another first line. */
    if (kept != NULL)
    {
        AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

        if (priv->warm_input != NULL)
        {
            cold_stdin = stdin_data;
            stdin_data = priv->warm_input(self);
            cold_input = priv->cold_input;
        }
    }

    run = stream_run_new(self, task, subprocess, stdin_data);
    run->fork_turn = ai_cli_client_fork_turn_begin(self);
    if (run->steerable && ai_cli_client_get_session_persistence(self))
    {
        AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);

        run->keep_key = g_strdup(prep->process_key);
        run->env_epoch = priv->env_epoch;
    }
    if (kept != NULL)
    {
        run->reused = TRUE;
        run->data_stream = g_object_ref(ai_cli_kept_get_output(kept));
        run->cold_argv = g_steal_pointer(&argv);
        run->cold_stdin = cold_stdin;
        run->cold_input = cold_input;
        if (cold_input != NULL)
        {
            run->warm_source = g_timeout_source_new(AI_CLI_WARM_TIMEOUT_MS);
            g_source_set_callback(run->warm_source, on_stream_warm_timeout,
                                  run, NULL);
            /* The thread-default context, for the reason the deadline gives. */
            g_source_attach(run->warm_source,
                            g_main_context_get_thread_default());
        }
        ai_cli_kept_unref(kept);
    }

    /*
     * The channel exists from here on (stream_run_start), or never will.
     * The run may already have finished, and dropped its task, by the
     * time stream_run_start() returns: hold it for the marker.
     */
    g_object_ref(task);
    stream_run_start(run);
    stream_starting_end(self, task);
    g_object_unref(task);
}

void
ai_cli_client_stream_run_async(
    AiCliClient         *self,
    GList               *messages,
    const gchar         *system_prompt,
    gint                 max_tokens,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask *task;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));

    task = g_task_new(self, cancellable, callback, user_data);
    ai_cli_client_note_failed_usage(self, NULL);

    /*
     * argv and stdin are built here; the files they need and the
     * executable lookup are done on a worker (VENTURE #291), and the
     * spawn happens in on_stream_prepared(), back on this context.  A
     * run that may be steerable says so meanwhile, so a steer in that
     * window hears "still starting" rather than "no turn".
     */
    if (ai_cli_steer_wants_open_input(self))
    {
        ai_cli_steer_starting_begin(self);
        g_object_set_data(G_OBJECT(task), CLI_STEER_STARTING_KEY,
                          GINT_TO_POINTER(TRUE));
    }

    ai_cli_client_prepare_launch_async(self, messages, system_prompt,
                                       max_tokens, TRUE, cancellable,
                                       on_stream_prepared, task);
}

/**
 * ai_cli_client_stream_run_finish:
 * @self: an #AiCliClient
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Finishes an ai_cli_client_stream_run_async() call.
 *
 * Returns: (transfer full) (nullable): the assembled #AiResponse, or %NULL
 */
AiResponse *
ai_cli_client_stream_run_finish(
    AiCliClient   *self,
    GAsyncResult  *result,
    GError       **error
){
    GError *local_error = NULL;
    AiResponse *response;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    response = g_task_propagate_pointer(G_TASK(result), &local_error);

    if (response == NULL)
    {
        ai_cli_limit_reclassify(self, &local_error);
        g_propagate_error(error, local_error);
    }

    return response;
}

/* Test the same projected slice used by argv and stdin builders: resumed
 * sessions must not attach historical images a second time. */
gboolean
ai_cli_messages_have_images(GList *messages)
{
	GList *l;
	GList *b;

	for (l = messages; l != NULL; l = l->next)
		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
			if (AI_IS_IMAGE_CONTENT(b->data)) return TRUE;
	return FALSE;
}

/* A native session already owns images from its earlier turns. This slice
 * applies even when legacy text projection still repeats textual history. */
GList *
ai_cli_client_messages_for_images(AiCliClient *self, GList *messages)
{
	const gchar *session = ai_cli_client_get_session_id(self);

	if (ai_cli_client_get_session_persistence(self) && session != NULL && *session)
		return g_list_last(messages);
	return messages;
}

/* Anthropic-style CLI input is one newline-delimited user event. Keep the
 * existing text projection (including its role boundaries) and attach the
 * actual image blocks alongside it, using their established wire serializer. */
gchar *
ai_cli_image_user_event(GList *messages, const gchar *text)
{
	return ai_cli_user_event(messages, text, NULL);
}

/* The same event with a caller-chosen "uuid", which claude echoes back on
 * the --replay-user-messages acknowledgement; NULL leaves it out. */
gchar *
ai_cli_user_event(GList *messages, const gchar *text, const gchar *uuid)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *json = NULL;
	GList *l;
	GList *b;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, "user");
	if (uuid != NULL)
	{
		json_builder_set_member_name(builder, "uuid");
		json_builder_add_string_value(builder, uuid);
	}
	json_builder_set_member_name(builder, "message");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "role");
	json_builder_add_string_value(builder, "user");
	json_builder_set_member_name(builder, "content");
	json_builder_begin_array(builder);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, "text");
	json_builder_set_member_name(builder, "text");
	json_builder_add_string_value(builder, text);
	json_builder_end_object(builder);
	for (l = messages; l != NULL; l = l->next)
		for (b = ai_message_get_content_blocks(l->data); b != NULL; b = b->next)
			if (AI_IS_IMAGE_CONTENT(b->data))
				json_builder_add_value(builder, ai_content_block_to_json(b->data));
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json = json_to_string(root, FALSE);
	return g_strconcat(json, "\n", NULL);
}

/**
 * ai_cli_client_can_disable_tools:
 * @self: an #AiCliClient
 *
 * Whether this CLI can be run with every tool off
 * (#AiCliClient:tools-disabled) in a way ai-glib can guarantee: no
 * built-in tool, no MCP server, nothing the model can use to act on the
 * machine.  A class datum (#AiCliClientClass.can_disable_tools).
 *
 * Since 0.20.0 four classes do: Claude Code and claude-tmux (`--tools ""
 * --strict-mcp-config --disable-slash-commands` and a Read deny rule;
 * claude-tmux also guards the pasted prompt), OpenCode (an agent of its
 * own with every tool off and every permission denied) and Grok Build
 * (an emptied tool list and `--deny '*'`).  Since 0.26.0 Codex (a model
 * catalog that declares no tool, and every tool feature disabled) and
 * Antigravity (an agent whose tool list is empty, plus deny rules) do
 * too.  Cursor and ACP either have no switch that removes every tool or
 * run tools the client is not asked about, so they answer %FALSE, and a
 * host that needs tools off should not offer them.  docs/effort-tools-local.org
 * has the flags, the CLI versions they were checked against, and why.
 *
 * Returns: %TRUE when tools-disabled is honoured
 *
 * Since: 0.19.0
 */
gboolean
ai_cli_client_can_disable_tools(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->can_disable_tools;
}

/**
 * ai_cli_client_get_tools_disabled:
 * @self: an #AiCliClient
 *
 * Gets #AiCliClient:tools-disabled.
 *
 * Returns: %TRUE when the CLI is to run with no tools
 *
 * Since: 0.19.0
 */
gboolean
ai_cli_client_get_tools_disabled(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);
    priv = ai_cli_client_get_instance_private(self);
    return priv->tools_disabled;
}

/**
 * ai_cli_client_set_tools_disabled:
 * @self: an #AiCliClient
 * @disabled: whether to run with no tools
 *
 * Sets #AiCliClient:tools-disabled.  Setting it on a class that cannot
 * honour it is allowed, and makes every later run fail before the CLI is
 * started: the switch never silently does nothing.
 *
 * Since: 0.19.0
 */
void
ai_cli_client_set_tools_disabled(
    AiCliClient *self,
    gboolean     disabled
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    priv = ai_cli_client_get_instance_private(self);
    disabled = disabled != FALSE;
    if (priv->tools_disabled == disabled)
        return;
    priv->tools_disabled = disabled;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TOOLS_DISABLED]);
}

/*
 * check_launch_words:
 *
 * The model and the effort level are words of the command line, and both
 * can come from a message or a stored conversation.  Neither may be read
 * as an option, and codex puts the effort inside a quoted TOML value.
 * Refused, not dropped: the default model is not the one asked for.
 */
static gboolean
check_launch_words(
    AiCliClient  *self,
    GError      **error
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    const gchar *p;
    const gchar *what = NULL;

    /* "ollama/<model>" passes the part after the slash on its own. */
    if (priv->model != NULL &&
        (priv->model[0] == '-' || strstr(priv->model, "/-") != NULL))
        what = "model";
    for (p = priv->model; what == NULL && p != NULL && *p != '\0'; p++)
        if (g_ascii_iscntrl(*p))
            what = "model";
    if (what == NULL && priv->effort_level != NULL &&
        priv->effort_level[0] != '\0' &&
        !ai_cli_session_id_is_valid(priv->effort_level))
        what = "effort level";
    if (what == NULL)
        return TRUE;
    g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                "%s was not started: the %s is not a valid name",
                G_OBJECT_TYPE_NAME(self), what);
    return FALSE;
}

/*
 * ai_cli_client_check_tools_internal:
 *
 * The fail-closed half of tools-disabled: refuses when it is set on a
 * class that cannot honour it.  Called before every launch of a CLI,
 * including the launches that do not go through ai_cli_client_spawn().
 * What else a launch must never carry is checked here too.
 */
gboolean
ai_cli_client_check_tools_internal(
    AiCliClient  *self,
    GError      **error
){
    AiCliClientPrivate *priv;

    if (!check_launch_words(self, error))
        return FALSE;
    priv = ai_cli_client_get_instance_private(self);
    if (priv->exclusive_mcp != NULL && !g_path_is_absolute(priv->exclusive_mcp))
    {
        /* The CLI runs in the working directory, where a relative name
         * would be the agent's file. */
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "%s was not started: exclusive-mcp-config '%s' is not an "
                    "absolute path",
                    G_OBJECT_TYPE_NAME(self), priv->exclusive_mcp);
        return FALSE;
    }
    if (priv->tools_disabled)
    {
        /* Stricter than confinement, so it decides alone when set. */
        if (AI_CLI_CLIENT_GET_CLASS(self)->can_disable_tools)
            return TRUE;
        g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                    "%s cannot be run with its tools turned off, so it was "
                    "not started (tools-disabled is set)",
                    G_OBJECT_TYPE_NAME(self));
        return FALSE;
    }
    if (!priv->confine_tools || AI_CLI_CLIENT_GET_CLASS(self)->can_confine_tools)
        return TRUE;
    g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                "%s cannot confine its own tools, so it was not started "
                "(confine-tools is set): %s",
                G_OBJECT_TYPE_NAME(self),
                ai_cli_client_get_confine_tools_refusal(self));
    return FALSE;
}

/**
 * ai_cli_client_can_confine_tools:
 * @self: an #AiCliClient
 *
 * Whether this CLI can be run with #AiCliClient:confine-tools in a way
 * ai-glib can guarantee: its own shell, file and web-fetch tools taken
 * away by the CLI's own static flags, MCP tools kept.  A class datum
 * (#AiCliClientClass.can_confine_tools).
 *
 * Claude Code, claude-tmux, Grok Build and OpenCode can.  Codex, Cursor,
 * Antigravity and ACP cannot; ai_cli_client_get_confine_tools_refusal()
 * says why for each.  docs/confine-tools.org has the flags and the CLI
 * versions they were checked against.
 *
 * Returns: %TRUE when confine-tools is honoured
 *
 * Since: 0.23.0
 */
gboolean
ai_cli_client_can_confine_tools(AiCliClient *self)
{
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);

    return AI_CLI_CLIENT_GET_CLASS(self)->can_confine_tools;
}

/**
 * ai_cli_client_get_confine_tools_refusal:
 * @self: an #AiCliClient
 *
 * Why this CLI cannot honour #AiCliClient:confine-tools, in a sentence
 * a person can act on.  A class datum
 * (#AiCliClientClass.confine_tools_refusal).
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL when
 *   ai_cli_client_can_confine_tools() is %TRUE
 *
 * Since: 0.23.0
 */
const gchar *
ai_cli_client_get_confine_tools_refusal(AiCliClient *self)
{
    AiCliClientClass *klass;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);

    klass = AI_CLI_CLIENT_GET_CLASS(self);
    if (klass->can_confine_tools)
        return NULL;
    /* A class that never said is refused all the same, with a reason. */
    return klass->confine_tools_refusal != NULL
        ? klass->confine_tools_refusal
        : "ai-glib has no verified way to take this CLI's own tools away";
}

/**
 * ai_cli_client_get_confine_tools:
 * @self: an #AiCliClient
 *
 * Gets #AiCliClient:confine-tools.
 *
 * Returns: %TRUE when the CLI is to run without its own host tools
 *
 * Since: 0.23.0
 */
gboolean
ai_cli_client_get_confine_tools(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), FALSE);
    priv = ai_cli_client_get_instance_private(self);
    return priv->confine_tools;
}

/**
 * ai_cli_client_set_confine_tools:
 * @self: an #AiCliClient
 * @confine: whether to take the CLI's own host tools away
 *
 * Sets #AiCliClient:confine-tools.  Setting it on a class that cannot
 * honour it is allowed, and makes every later run fail before the CLI
 * is started: the switch never silently does nothing.
 *
 * Since: 0.23.0
 */
void
ai_cli_client_set_confine_tools(
    AiCliClient *self,
    gboolean     confine
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    priv = ai_cli_client_get_instance_private(self);
    confine = confine != FALSE;
    if (priv->confine_tools == confine)
        return;
    priv->confine_tools = confine;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_CONFINE_TOOLS]);
}

/*
 * ai_cli_client_mcp_isolated_internal:
 *
 * Whether the CLI must be kept to the MCP servers its host named: the
 * host gave it one configuration file, or confined its tools.
 */
gboolean
ai_cli_client_mcp_isolated_internal(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    priv = ai_cli_client_get_instance_private(self);
    return priv->exclusive_mcp != NULL || ai_cli_client_confined_internal(self);
}

/**
 * ai_cli_client_get_exclusive_mcp_config:
 * @self: an #AiCliClient
 *
 * Gets #AiCliClient:exclusive-mcp-config.
 *
 * Returns: (transfer none) (nullable) (type filename): the path, or %NULL
 *
 * Since: 0.28.0
 */
const gchar *
ai_cli_client_get_exclusive_mcp_config(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    priv = ai_cli_client_get_instance_private(self);
    return priv->exclusive_mcp;
}

/**
 * ai_cli_client_set_exclusive_mcp_config:
 * @self: an #AiCliClient
 * @path: (nullable) (type filename): an absolute path, or %NULL for none
 *
 * Sets #AiCliClient:exclusive-mcp-config.  An empty string is %NULL.
 *
 * Since: 0.28.0
 */
void
ai_cli_client_set_exclusive_mcp_config(
    AiCliClient *self,
    const gchar *path
){
    AiCliClientPrivate *priv;

    g_return_if_fail(AI_IS_CLI_CLIENT(self));
    priv = ai_cli_client_get_instance_private(self);
    if (path != NULL && path[0] == '\0')
        path = NULL;
    if (g_strcmp0(priv->exclusive_mcp, path) == 0)
        return;
    g_free(priv->exclusive_mcp);
    priv->exclusive_mcp = g_strdup(path);
    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_EXCLUSIVE_MCP_CONFIG]);
}

/*
 * ai_cli_client_note_failed_usage:
 * @response: (nullable): what a run that failed had built, or %NULL as the
 *   next one starts
 *
 * Keeps what @response says was used for ai_cli_client_steal_failed_usage(),
 * before it is dropped for the error.
 */
void
ai_cli_client_note_failed_usage(
    AiCliClient *self,
    AiResponse  *response
){
    AiCliClientPrivate *priv = ai_cli_client_get_instance_private(self);
    AiUsage *usage = response != NULL ? ai_response_get_usage(response) : NULL;

    g_clear_pointer(&priv->failed_usage, ai_usage_free);
    if (usage == NULL)
        return;
    priv->failed_usage = ai_usage_copy(usage);
    priv->failed_cost = ai_response_get_cost_micros(response);
}

/**
 * ai_cli_client_steal_failed_usage:
 * @self: an #AiCliClient
 * @cost_micros: (out) (optional): its cost in millionths of a US dollar,
 *   or -1 when that is not known
 *
 * What the last turn used, when it failed or was cancelled and the CLI had
 * said by then.  A failed turn has no #AiResponse to read it from, and was
 * paid for all the same.  Call it where the error is received, before the
 * next turn is started.  It is handed over once: a turn that fails before
 * its CLI is started used nothing, and what the one before it used is not
 * read again.  Today codex reports it, over app-server, and any
 * CLI whose stream names its usage before it fails.
 *
 * Returns: (transfer full) (nullable): the usage, or %NULL when the last
 *   turn succeeded, nothing is known of what it used, or it was taken
 *
 * Since: 0.28.0
 */
AiUsage *
ai_cli_client_steal_failed_usage(
    AiCliClient *self,
    gint64      *cost_micros
){
    AiCliClientPrivate *priv;

    if (cost_micros != NULL)
        *cost_micros = -1;
    g_return_val_if_fail(AI_IS_CLI_CLIENT(self), NULL);
    priv = ai_cli_client_get_instance_private(self);
    if (priv->failed_usage == NULL)
        return NULL;
    if (cost_micros != NULL)
        *cost_micros = priv->failed_cost;
    return g_steal_pointer(&priv->failed_usage);
}

/*
 * ai_cli_client_confined_internal:
 *
 * Whether a class's argv builder should apply its confine mapping: set,
 * and not overridden by the stricter tools-disabled.
 */
gboolean
ai_cli_client_confined_internal(AiCliClient *self)
{
    AiCliClientPrivate *priv;

    priv = ai_cli_client_get_instance_private(self);
    return priv->confine_tools && !priv->tools_disabled;
}
