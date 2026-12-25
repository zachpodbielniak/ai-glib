/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#include "core/ai-json-util.h"
#include "core/ai-error.h"

/* Merge the native Bash sandbox switch into settings without discarding
 * hooks, permissions, network rules or filesystem rules. NULL inherits. */
static inline gchar *
ai_claude_sandbox_settings(const gchar *settings, const gchar *mode, GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *contents = NULL;
    JsonObject *root, *sandbox;
    gboolean enabled;

    if (mode == NULL) return g_strdup(settings);
    if (g_strcmp0(mode, "enabled") != 0 && g_strcmp0(mode, "disabled") != 0)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "Claude sandbox must be enabled or disabled");
        return NULL;
    }
    enabled = g_str_equal(mode, "enabled");
    while (settings != NULL && g_ascii_isspace(*settings)) settings++;
    if (settings != NULL && *settings && *settings != '{')
    {
        if (!g_file_get_contents(settings, &contents, NULL, error)) return NULL;
        settings = contents;
    }
    if (!json_parser_load_from_data(parser, settings != NULL && *settings ? settings : "{}", -1, error))
        return NULL;
    root = ai_json_root_object(parser);
    if (root == NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Claude settings must be a JSON object");
        return NULL;
    }
    sandbox = ai_json_get_object(root, "sandbox");
    if (sandbox == NULL && ai_json_get_node(root, "sandbox") != NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "Claude sandbox settings must be a JSON object");
        return NULL;
    }
    if (sandbox == NULL)
    {
        sandbox = json_object_new();
        json_object_set_object_member(root, "sandbox", sandbox);
    }
    json_object_set_boolean_member(sandbox, "enabled", enabled);
    if (enabled)
    {
        json_object_set_boolean_member(sandbox, "allowUnsandboxedCommands", FALSE);
        json_object_set_boolean_member(sandbox, "failIfUnavailable", TRUE);
    }
    return json_to_string(json_parser_get_root(parser), FALSE);
}

/*
 * The tools claude is told to deny when it runs with tools turned off
 * (#AiCliClient:tools-disabled).  `--tools ""` already removes every
 * built-in tool; these rules close what `--tools` does not reach.  Read
 * is the one that matters: claude expands an `@path` mention in the
 * prompt into the file's contents (or a directory's listing) before the
 * model sees it, with no tool call, and only a Read deny rule stops
 * that.  Checked against claude 2.1.345.  The rest are belt and braces.
 */
static const gchar * const AI_CLAUDE_NO_TOOLS_DENY[] = {
    "Read", "Edit", "Write", "Bash", "WebFetch", "WebSearch", NULL
};

static inline gchar *
ai_claude_deny_settings(const gchar *settings, const gchar * const *rules,
                        GError **error);

/*
 * ai_claude_no_tools_settings:
 * @settings: (nullable): the --settings value: inline JSON, a file path,
 *   or %NULL
 * @error: return location for a #GError
 *
 * Merges the tools-off deny rules into @settings, keeping everything
 * else (hooks, other permissions, sandbox).  A deny rule beats any allow
 * rule and every permission mode, including bypassPermissions, so the
 * user's own settings files cannot undo it.
 *
 * Returns: (transfer full) (nullable): inline JSON, or %NULL on error
 */
static inline gchar *
ai_claude_no_tools_settings(const gchar *settings, GError **error)
{
    return ai_claude_deny_settings(settings, AI_CLAUDE_NO_TOOLS_DENY, error);
}

/*
 * #AiCliClient:confine-tools for claude (claude-code and claude-tmux).
 *
 * The built-ins left in the tool list.  ToolSearch is what reaches MCP
 * tools Claude Code defers when a session has many (checked against
 * claude 2.1.346: with 121 MCP tools and `--tools ""` the session still
 * listed them directly, but a future default that defers them would
 * leave a confined agent with no way to load its own tools).  Neither
 * touches the machine.
 */
#define AI_CLAUDE_CONFINE_TOOLS "ToolSearch,TodoWrite"

/*
 * The built-ins named in --disallowedTools.  A flag, so an unknown or
 * retired name is harmless; the list errs long.  `--tools` already
 * removes every built-in it does not name, so this is the second layer.
 */
#define AI_CLAUDE_CONFINE_DISALLOWED \
    "Bash,BashOutput,KillShell,Read,Write,Edit,MultiEdit,NotebookEdit," \
    "Glob,Grep,LS,Task,Agent,WebFetch,PowerShell,Monitor"

/*
 * The deny rules merged into --settings.  Kept to names claude knows
 * well: a settings file that fails validation is silently ignored, and
 * that would take the caller's own hooks (a PreToolUse policy hook) down
 * with it.  A deny rule beats every allow rule and every permission mode,
 * bypassPermissions included, and Read also stops an `@path` in a prompt
 * being expanded into the file.
 */
static const gchar * const AI_CLAUDE_CONFINE_DENY[] = {
    "Bash", "Read", "Write", "Edit", "NotebookEdit", "Glob", "Grep",
    "WebFetch", "Task", NULL
};

/*
 * ai_claude_confined_setting_sources:
 * @wanted: (nullable): the caller's --setting-sources, or %NULL for all
 *
 * What a confined claude may load of @wanted: the user's settings at most.
 * `project` and `local` are files in the working directory, which the
 * agent writes.  Checked against claude 2.1.355: with `user` alone, or an
 * empty value, no hook, skill, command or agent of the working directory
 * is loaded.
 *
 * Returns: the flag's value; "" loads no settings file
 */
static inline const gchar *
ai_claude_confined_setting_sources(const gchar *wanted)
{
    g_auto(GStrv) parts = NULL;
    guint i;

    if (wanted == NULL || *wanted == '\0')
        return "user";
    parts = g_strsplit(wanted, ",", -1);
    for (i = 0; parts[i] != NULL; i++)
    {
        if (g_str_equal(g_strstrip(parts[i]), "user"))
            return "user";
    }
    return "";
}

/*
 * ai_claude_deny_settings:
 * @settings: (nullable): the --settings value: inline JSON, a file path,
 *   or %NULL
 * @rules: (array zero-terminated=1): deny rules to merge in
 * @error: return location for a #GError
 *
 * Merges @rules into permissions.deny of @settings, keeping everything
 * else (hooks, other permissions, sandbox).
 *
 * Returns: (transfer full) (nullable): inline JSON, or %NULL on error
 */
static inline gchar *
ai_claude_deny_settings(const gchar *settings, const gchar * const *rules,
                        GError **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *contents = NULL;
    JsonObject *root, *permissions;
    JsonArray *deny;
    guint i, j;

    /* Same input forms as ai_claude_sandbox_settings(): JSON or a path. */
    while (settings != NULL && g_ascii_isspace(*settings)) settings++;
    if (settings != NULL && *settings && *settings != '{')
    {
        if (!g_file_get_contents(settings, &contents, NULL, error)) return NULL;
        settings = contents;
    }
    if (!json_parser_load_from_data(parser, settings != NULL && *settings ? settings : "{}", -1, error))
        return NULL;
    root = ai_json_root_object(parser);
    if (root == NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Claude settings must be a JSON object");
        return NULL;
    }

    /* permissions and permissions.deny, created when absent. */
    permissions = ai_json_get_object(root, "permissions");
    if (permissions == NULL && ai_json_get_node(root, "permissions") != NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "Claude permissions settings must be a JSON object");
        return NULL;
    }
    if (permissions == NULL)
    {
        permissions = json_object_new();
        json_object_set_object_member(root, "permissions", permissions);
    }
    deny = ai_json_get_array(permissions, "deny");
    if (deny == NULL && ai_json_get_node(permissions, "deny") != NULL)
    {
        g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                            "Claude permissions.deny must be a JSON array");
        return NULL;
    }
    if (deny == NULL)
    {
        deny = json_array_new();
        json_object_set_array_member(permissions, "deny", deny);
    }

    /* Append each rule the caller's list does not already carry. */
    for (i = 0; rules[i] != NULL; i++)
    {
        gboolean present = FALSE;

        for (j = 0; j < json_array_get_length(deny); j++)
        {
            JsonNode *node = json_array_get_element(deny, j);

            if (JSON_NODE_HOLDS_VALUE(node) &&
                g_strcmp0(json_node_get_string(node), rules[i]) == 0)
                present = TRUE;
        }
        if (!present)
            json_array_add_string_element(deny, rules[i]);
    }
    return json_to_string(json_parser_get_root(parser), FALSE);
}
