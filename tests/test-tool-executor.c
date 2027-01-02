/*
 * test-tool-executor.c - Unit tests for AiToolExecutor
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "convenience/ai-tool-executor.h"
#include "convenience/ai-search-provider.h"
#include "model/ai-tool-use.h"
#include "agent/ai-mock-provider.h"

/* ================================================================
 * Helpers
 * ================================================================ */

static AiToolUse *
make_tool_use (const gchar *name, const gchar *input_json)
{
    return ai_tool_use_new_from_json_string ("test-id-1", name, input_json);
}

/* ================================================================
 * Construction tests
 * ================================================================ */

static void
test_executor_new (void)
{
    g_autoptr(AiToolExecutor) exec = NULL;
    GList   *tools;
    GList   *iter;
    gboolean has_bash       = FALSE;
    gboolean has_read       = FALSE;
    gboolean has_write      = FALSE;
    gboolean has_edit       = FALSE;
    gboolean has_glob       = FALSE;
    gboolean has_grep       = FALSE;
    gboolean has_ls         = FALSE;
    gboolean has_web_fetch  = FALSE;
    gboolean has_web_search = FALSE;

    exec  = ai_tool_executor_new ();
    g_assert_nonnull (exec);
    g_assert_true (AI_IS_TOOL_EXECUTOR (exec));

    tools = ai_tool_executor_get_tools (exec);
    g_assert_nonnull (tools);

    for (iter = tools; iter != NULL; iter = iter->next)
    {
        const gchar *n = ai_tool_get_name (iter->data);

        if (g_strcmp0 (n, "bash")       == 0) has_bash       = TRUE;
        if (g_strcmp0 (n, "read")       == 0) has_read       = TRUE;
        if (g_strcmp0 (n, "write")      == 0) has_write      = TRUE;
        if (g_strcmp0 (n, "edit")       == 0) has_edit       = TRUE;
        if (g_strcmp0 (n, "glob")       == 0) has_glob       = TRUE;
        if (g_strcmp0 (n, "grep")       == 0) has_grep       = TRUE;
        if (g_strcmp0 (n, "ls")         == 0) has_ls         = TRUE;
        if (g_strcmp0 (n, "web_fetch")  == 0) has_web_fetch  = TRUE;
        if (g_strcmp0 (n, "web_search") == 0) has_web_search = TRUE;
    }

    g_assert_true  (has_bash);
    g_assert_true  (has_read);
    g_assert_true  (has_write);
    g_assert_true  (has_edit);
    g_assert_true  (has_glob);
    g_assert_true  (has_grep);
    g_assert_true  (has_ls);
    g_assert_true  (has_web_fetch);
    /* web_search must NOT be present without a provider */
    g_assert_false (has_web_search);
}

/* web_fetch must advertise both 'url' (required) and 'prompt' (optional). */
static void
test_executor_web_fetch_params (void)
{
    g_autoptr(AiToolExecutor) exec = NULL;
    GList            *tools;
    GList            *iter;
    AiTool             *web_fetch = NULL;
    g_autoptr(JsonNode) params = NULL;
    g_autofree gchar   *json = NULL;

    exec  = ai_tool_executor_new ();
    tools = ai_tool_executor_get_tools (exec);

    for (iter = tools; iter != NULL; iter = iter->next)
    {
        if (g_strcmp0 (ai_tool_get_name (iter->data), "web_fetch") == 0)
        {
            web_fetch = iter->data;
            break;
        }
    }
    g_assert_nonnull (web_fetch);

    params = ai_tool_get_parameters_json (web_fetch);
    g_assert_nonnull (params);
    json = json_to_string (params, FALSE);

    g_assert_nonnull (json);
    g_assert_true (g_strstr_len (json, -1, "\"url\"") != NULL);
    g_assert_true (g_strstr_len (json, -1, "\"prompt\"") != NULL);
}

/* ================================================================
 * bash
 * ================================================================ */

static void
test_executor_bash_echo (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;

    exec     = ai_tool_executor_new ();
    tool_use = make_tool_use ("bash", "{\"command\": \"echo hello\"}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    g_assert_no_error (err);
    g_assert_nonnull (result);
    g_assert_true (g_strstr_len (result, -1, "hello") != NULL);
}

static void
test_executor_bash_exit_code (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;

    exec     = ai_tool_executor_new ();
    tool_use = make_tool_use ("bash", "{\"command\": \"exit 42\"}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    /* Should succeed (return a string) but prefix with the exit code */
    g_assert_no_error (err);
    g_assert_nonnull (result);
    g_assert_true (g_strstr_len (result, -1, "42") != NULL);
}

static void
test_executor_bash_binary_output (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(AiToolUse) use = make_tool_use (
        "bash", "{\"command\":\"printf '\\\\377'\"}");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *result = ai_tool_executor_execute (executor, use, NULL, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (result, ==, "\357\277\275");
}

/* ================================================================
 * read / write
 * ================================================================ */

static void
test_executor_read_write (void)
{
    g_autoptr(AiToolExecutor) exec      = NULL;
    g_autofree gchar         *tmp_path  = NULL;
    g_autofree gchar         *write_json = NULL;
    g_autofree gchar         *read_json  = NULL;
    g_autoptr(AiToolUse)      write_use  = NULL;
    g_autoptr(AiToolUse)      read_use   = NULL;
    g_autofree gchar         *wr         = NULL;
    g_autofree gchar         *rd         = NULL;
    g_autoptr(GError)         err        = NULL;
    gint                      fd;

    exec = ai_tool_executor_new ();

    fd       = g_file_open_tmp ("ai-glib-test-XXXXXX", &tmp_path, &err);
    g_assert_no_error (err);
    close (fd);

    write_json = g_strdup_printf (
        "{\"path\": \"%s\", \"content\": \"hello world\"}",
        tmp_path);
    write_use = make_tool_use ("write", write_json);
    wr        = ai_tool_executor_execute (exec, write_use, NULL, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (wr, ==, "OK");

    read_json = g_strdup_printf ("{\"path\": \"%s\"}", tmp_path);
    read_use  = make_tool_use ("read", read_json);
    rd        = ai_tool_executor_execute (exec, read_use, NULL, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (rd, ==, "hello world");

    g_unlink (tmp_path);
}

/* One range of the file at PATH. */
static gchar *
read_range (AiToolExecutor *exec, const gchar *path, gint offset, gint limit)
{
    g_autofree gchar     *json = g_strdup_printf (
        "{\"path\": \"%s\", \"offset\": %d, \"limit\": %d}", path, offset, limit);
    g_autoptr(AiToolUse)  use  = make_tool_use ("read", json);
    g_autoptr(GError)     err  = NULL;
    gchar                *text = ai_tool_executor_execute (exec, use, NULL, &err);

    g_assert_no_error (err);
    g_assert_true (g_utf8_validate (text, -1, NULL));
    return text;
}

/* A byte range never splits a character, consecutive ranges lose and repeat
 * nothing, and a file that is not UTF-8 is still text when it comes back. */
static void
test_executor_read_ranges (void)
{
    g_autoptr(AiToolExecutor) exec   = ai_tool_executor_new ();
    g_autoptr(GString)        joined = g_string_new (NULL);
    g_autofree gchar         *path   = NULL;
    g_autofree gchar         *tiny   = NULL;
    g_autofree gchar         *latin  = NULL;
    const gchar              *text   = "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80z";
    gint                      fd     = g_file_open_tmp ("ai-glib-test-XXXXXX", &path, NULL);
    guint                     i;

    g_assert_cmpint (fd, >=, 0);
    close (fd);

    g_assert_true (g_file_set_contents (path, text, -1, NULL));
    for (i = 0; i < strlen (text); i += 5)
    {
        g_autofree gchar *part = read_range (exec, path, (gint) i, 5);

        g_string_append (joined, part);
    }
    g_assert_cmpstr (joined->str, ==, text);

    tiny = read_range (exec, path, 1, 1);
    g_assert_cmpstr (tiny, ==, "\xc3\xa9");

    g_assert_true (g_file_set_contents (path, "caf\xe9 au lait", -1, NULL));
    latin = read_range (exec, path, 0, -1);
    g_assert_cmpstr (latin, ==, "caf\xef\xbf\xbd au lait");

    g_unlink (path);
}

/* ================================================================
 * edit
 * ================================================================ */

static void
test_executor_edit (void)
{
    g_autoptr(AiToolExecutor) exec      = NULL;
    g_autofree gchar         *tmp_path  = NULL;
    g_autofree gchar         *edit_json = NULL;
    g_autofree gchar         *read_json = NULL;
    g_autoptr(AiToolUse)      edit_use  = NULL;
    g_autoptr(AiToolUse)      read_use  = NULL;
    g_autofree gchar         *er        = NULL;
    g_autofree gchar         *rd        = NULL;
    g_autoptr(GError)         err       = NULL;
    gint                      fd;

    exec = ai_tool_executor_new ();

    fd      = g_file_open_tmp ("ai-glib-test-XXXXXX", &tmp_path, &err);
    g_assert_no_error (err);
    close (fd);
    g_file_set_contents (tmp_path, "foo bar baz", -1, NULL);

    edit_json = g_strdup_printf (
        "{\"path\": \"%s\", \"old_string\": \"bar\", \"new_string\": \"qux\"}",
        tmp_path);
    edit_use = make_tool_use ("edit", edit_json);
    er       = ai_tool_executor_execute (exec, edit_use, NULL, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (er, ==, "OK");

    read_json = g_strdup_printf ("{\"path\": \"%s\"}", tmp_path);
    read_use  = make_tool_use ("read", read_json);
    rd        = ai_tool_executor_execute (exec, read_use, NULL, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (rd, ==, "foo qux baz");

    g_unlink (tmp_path);
}

/* ================================================================
 * glob
 * ================================================================ */

static void
test_executor_glob (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autofree gchar         *tmp_path = NULL;
    g_autofree gchar         *tmp_dir  = NULL;
    g_autofree gchar         *json     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;
    gint                      fd;

    exec = ai_tool_executor_new ();

    /*
     * Create a known file ending in .tmp in a directory of its own.  The
     * walk stops after WALK_MAX_ENTRIES, so globbing the shared temporary
     * directory fails on a host whose /tmp holds more than that.
     */
    tmp_dir = g_dir_make_tmp ("ai-glib-glob-test-XXXXXX", &err);
    g_assert_no_error (err);
    tmp_path = g_build_filename (tmp_dir, "ai-glib-glob-test-file.tmp", NULL);
    fd = g_open (tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    g_assert_cmpint (fd, >=, 0);
    close (fd);

    json = g_strdup_printf (
        "{\"pattern\": \"ai-glib-glob-test-*.tmp\", \"path\": \"%s\"}",
        tmp_dir);
    tool_use = make_tool_use ("glob", json);
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    g_assert_no_error (err);
    g_assert_nonnull (result);
    g_assert_true (g_strstr_len (result, -1, ".tmp") != NULL);

    g_assert_cmpint (g_unlink (tmp_path), ==, 0);
    g_assert_cmpint (g_rmdir (tmp_dir), ==, 0);
}

/* A search over a large tree has to stop when its turn is cancelled. A voice
 * call's deadline cancels the turn and waits for it to end; a walk of a whole
 * home directory on a slow disk that ignored the cancel kept the call deaf
 * until it finished. */
static void
test_executor_search_cancelled (gconstpointer data)
{
    const gchar              *tool = data;
    g_autoptr(AiToolExecutor) exec   = ai_tool_executor_new ();
    g_autoptr(GCancellable)   cancel = g_cancellable_new ();
    g_autofree gchar         *dir    = g_dir_make_tmp ("ai-glib-search-XXXXXX", NULL);
    g_autofree gchar         *sub    = g_build_filename (dir, "sub", NULL);
    g_autofree gchar         *file   = g_build_filename (sub, "match.txt", NULL);
    g_autofree gchar         *json   = NULL;
    g_autoptr(AiToolUse)      use    = NULL;
    g_autofree gchar         *result = NULL;
    g_autoptr(GError)         err    = NULL;

    g_assert_cmpint (g_mkdir (sub, 0700), ==, 0);
    g_assert_true (g_file_set_contents (file, "needle\n", -1, NULL));
    json = g_strdup_printf ("{\"pattern\": \"%s\", \"path\": \"%s\"}",
                            g_str_equal (tool, "glob") ? "*.txt" : "needle", dir);
    use = make_tool_use (tool, json);
    g_cancellable_cancel (cancel);
    result = ai_tool_executor_execute (exec, use, cancel, &err);

    g_assert_error (err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_null (result);
    g_unlink (file);
    g_rmdir (sub);
    g_rmdir (dir);
}

/* grep reads only regular files. A FIFO, a device or /proc/kmsg met on a
 * walk blocks the read itself, where no cancel can reach it: a search of "/"
 * then never ends, and a voice call waiting on the turn stays deaf. */
static void
test_executor_grep_skips_special_files (void)
{
    g_autoptr(AiToolExecutor) exec   = ai_tool_executor_new ();
    g_autofree gchar         *dir    = g_dir_make_tmp ("ai-glib-grep-fifo-XXXXXX", NULL);
    g_autofree gchar         *fifo   = g_build_filename (dir, "pipe", NULL);
    g_autofree gchar         *link   = g_build_filename (dir, "pipe-link", NULL);
    g_autofree gchar         *alias  = g_build_filename (dir, "alias.txt", NULL);
    g_autofree gchar         *file   = g_build_filename (dir, "note.txt", NULL);
    g_autofree gchar         *json   = NULL;
    g_autoptr(AiToolUse)      use    = NULL;
    g_autofree gchar         *result = NULL;
    g_autoptr(GError)         err    = NULL;

    g_assert_cmpint (mkfifo (fifo, 0600), ==, 0);
    g_assert_cmpint (symlink (fifo, link), ==, 0);
    g_assert_true (g_file_set_contents (file, "needle\n", -1, NULL));
    g_assert_cmpint (symlink ("note.txt", alias), ==, 0);
    json = g_strdup_printf ("{\"pattern\": \"needle\", \"path\": \"%s\"}", dir);
    use = make_tool_use ("grep", json);
    result = ai_tool_executor_execute (exec, use, NULL, &err);

    g_assert_no_error (err);
    g_assert_nonnull (strstr (result, "note.txt:1: needle"));
    g_assert_nonnull (strstr (result, "alias.txt:1: needle"));
    g_unlink (link);
    g_unlink (alias);
    g_unlink (fifo);
    g_unlink (file);
    g_rmdir (dir);
}

/* ================================================================
 * grep
 * ================================================================ */

static void
test_executor_grep (void)
{
    g_autoptr(AiToolExecutor) exec      = NULL;
    g_autofree gchar         *tmp_path  = NULL;
    g_autofree gchar         *grep_json = NULL;
    g_autoptr(AiToolUse)      grep_use  = NULL;
    g_autofree gchar         *result    = NULL;
    g_autoptr(GError)         err       = NULL;
    gint                      fd;

    exec = ai_tool_executor_new ();

    fd = g_file_open_tmp ("ai-glib-test-XXXXXX", &tmp_path, &err);
    g_assert_no_error (err);
    close (fd);
    g_file_set_contents (tmp_path,
                         "line one\nFOUND_MARKER here\nline three\n",
                         -1, NULL);

    grep_json = g_strdup_printf (
        "{\"pattern\": \"FOUND_MARKER\", \"path\": \"%s\"}", tmp_path);
    grep_use = make_tool_use ("grep", grep_json);
    result   = ai_tool_executor_execute (exec, grep_use, NULL, &err);

    g_assert_no_error (err);
    g_assert_nonnull (result);
    g_assert_true (g_strstr_len (result, -1, "FOUND_MARKER") != NULL);

    g_unlink (tmp_path);
}

/* ================================================================
 * ls
 * ================================================================ */

static void
test_executor_ls (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;

    exec     = ai_tool_executor_new ();
    tool_use = make_tool_use ("ls", "{\"path\": \"/tmp\"}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    g_assert_no_error (err);
    g_assert_nonnull (result);
    /* /tmp should have at least one entry */
    g_assert_true (strlen (result) > 0);
}

/* ================================================================
 * web_search without provider
 * ================================================================ */

static void
test_executor_web_search_no_provider (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;

    exec     = ai_tool_executor_new ();
    tool_use = make_tool_use ("web_search", "{\"query\": \"test\"}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    /* Should return an error since no provider is configured */
    g_assert_null (result);
    g_assert_nonnull (err);
}

/* ================================================================
 * Unknown tool
 * ================================================================ */

static void
test_executor_unknown_tool (void)
{
    g_autoptr(AiToolExecutor) exec     = NULL;
    g_autoptr(AiToolUse)      tool_use = NULL;
    g_autofree gchar         *result   = NULL;
    g_autoptr(GError)         err      = NULL;

    exec     = ai_tool_executor_new ();
    tool_use = make_tool_use ("nonexistent_tool", "{}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    g_assert_null (result);
    g_assert_nonnull (err);
}

/* ================================================================
 * register_callback
 * ================================================================ */

typedef struct
{
    gint   call_count;
    gchar *last_query;
} CallbackState;

static gchar *
my_lookup_tool (
    AiToolUse    *tool_use,
    GCancellable *cancellable,
    GError      **error,
    gpointer      user_data
){
    CallbackState *state = user_data;
    const gchar   *query;

    (void)cancellable;
    (void)error;

    state->call_count++;

    query = ai_tool_use_get_input_string (tool_use, "query");
    g_clear_pointer (&state->last_query, g_free);
    state->last_query = g_strdup (query);

    return g_strdup_printf ("looked up: %s", query != NULL ? query : "(none)");
}

static void
test_executor_register_callback (void)
{
    g_autoptr(AiToolExecutor) exec      = NULL;
    g_autoptr(AiTool)         tool      = NULL;
    g_autoptr(AiToolUse)      tool_use  = NULL;
    g_autofree gchar         *result    = NULL;
    g_autoptr(GError)         err       = NULL;
    CallbackState             state     = { 0, NULL };
    GList                    *tools;
    GList                    *iter;
    gboolean                  found_my_tool = FALSE;

    exec = ai_tool_executor_new ();
    tool = ai_tool_new ("my_lookup", "Look something up");
    ai_tool_add_parameter (tool, "query", "string", "what to look up", TRUE);

    ai_tool_executor_register_callback (exec, tool, my_lookup_tool, &state, NULL);

    /* Tool should be visible to the model via get_tools() */
    tools = ai_tool_executor_get_tools (exec);
    for (iter = tools; iter != NULL; iter = iter->next)
    {
        if (g_strcmp0 (ai_tool_get_name (iter->data), "my_lookup") == 0)
        {
            found_my_tool = TRUE;
            break;
        }
    }
    g_assert_true (found_my_tool);

    /* Execute dispatches to the callback */
    tool_use = make_tool_use ("my_lookup", "{\"query\": \"weather\"}");
    result   = ai_tool_executor_execute (exec, tool_use, NULL, &err);

    g_assert_no_error (err);
    g_assert_cmpstr (result, ==, "looked up: weather");
    g_assert_cmpint (state.call_count, ==, 1);
    g_assert_cmpstr (state.last_query, ==, "weather");

    /* Unregister removes it from both the dispatch and the tool list */
    ai_tool_executor_unregister (exec, "my_lookup");

    tools = ai_tool_executor_get_tools (exec);
    found_my_tool = FALSE;
    for (iter = tools; iter != NULL; iter = iter->next)
    {
        if (g_strcmp0 (ai_tool_get_name (iter->data), "my_lookup") == 0)
        {
            found_my_tool = TRUE;
            break;
        }
    }
    g_assert_false (found_my_tool);

    g_clear_pointer (&state.last_query, g_free);
}

/* ================================================================
 * main
 * ================================================================ */

/* ================================================================
 * run_full: handing back the conversation the run produced
 * ================================================================ */

/* The plain run() drops every message it generated, so a caller who
 * wants to carry on has the final text and no record of how the model
 * got there -- and a follow-up sent on top of that shows the model none
 * of its own previous turn.  run_full() is what makes continuing
 * possible, so what matters is that it returns exactly the new messages
 * and none of the caller's. */
static void
test_executor_run_full_returns_new_messages (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("hello");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = NULL;
    GList *produced = NULL;

    ai_mock_provider_push_text (mock, "hi there");
    messages = g_list_append (NULL, user);

    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, &produced, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (reply, ==, "hi there");

    /* The assistant turn, and only it: the caller's own message must not
     * come back, or appending the result to a session would duplicate
     * every message on every turn. */
    g_assert_nonnull (produced);
    g_assert_cmpuint (g_list_length (produced), ==, 1);
    g_assert_true (produced->data != (gpointer) user);

    g_list_free_full (produced, g_object_unref);
    g_list_free (messages);
}

/* A tool call means the run generates an assistant turn AND a tool
 * result; both have to come back or the replayed history is invalid --
 * a tool_use with no matching tool_result is rejected by every provider
 * that checks. */
static void
test_executor_run_full_includes_tool_results (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("run something");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = NULL;
    GList *produced = NULL;

    ai_mock_provider_push_tool_use (mock, "bash",
                                    "{\"command\": \"echo hi\"}");
    ai_mock_provider_push_text (mock, "it said hi");
    messages = g_list_append (NULL, user);

    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, &produced, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (reply, ==, "it said hi");
    /* assistant(tool_use) + tool_result + assistant(text) */
    g_assert_cmpuint (g_list_length (produced), >=, 3);

    g_list_free_full (produced, g_object_unref);
    g_list_free (messages);
}

/* A command that prints megabytes must not put megabytes into the
 * conversation: every later turn resends it. A voice call that grepped a
 * notes tree, .git included, grew to 2.7 million tokens and every turn after
 * failed. The start and the end are kept, with a note of what was cut. */
static const gchar *
tool_result_text (GList *messages)
{
    GList *l, *b;

    for (l = messages; l != NULL; l = l->next)
        for (b = ai_message_get_content_blocks (l->data); b != NULL; b = b->next)
            if (AI_IS_TOOL_RESULT (b->data))
                return ai_tool_result_get_content (b->data);
    return NULL;
}

static void
test_executor_caps_tool_output (gconstpointer data)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("search everything");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = NULL;
    GList *produced = NULL;
    const gchar *text;
    guint cap = GPOINTER_TO_UINT (data);

    if (cap != G_MAXUINT)
        g_object_set (exec, "max-tool-result-bytes", cap, NULL);
    else
        g_object_get (exec, "max-tool-result-bytes", &cap, NULL);
    g_assert_cmpuint (cap, >, 0);
    /* 400 KB: "START", 400 000 x's, "END". */
    ai_mock_provider_push_tool_use (mock, "bash",
        "{\"command\": \"printf START; head -c 400000 /dev/zero | tr '\\\\\\\\0' x; printf END\"}");
    ai_mock_provider_push_text (mock, "done");
    messages = g_list_append (NULL, user);

    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, &produced, &error);

    g_assert_no_error (error);
    text = tool_result_text (produced);
    g_assert_nonnull (text);
    g_assert_cmpuint (strlen (text), <=, cap + 256);
    g_assert_true (g_str_has_prefix (text, "START"));
    g_assert_true (g_str_has_suffix (text, "END"));
    g_assert_nonnull (strstr (text, "bytes of output omitted"));
    g_assert_true (g_utf8_validate (text, -1, NULL));

    g_list_free_full (produced, g_object_unref);
    g_list_free (messages);
}

/* Output under the cap is untouched, byte for byte. */
static void
test_executor_small_output_untouched (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("run something");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = NULL;
    GList *produced = NULL;

    ai_mock_provider_push_tool_use (mock, "bash",
                                    "{\"command\": \"printf 'caf\\\\303\\\\251 ok'\"}");
    ai_mock_provider_push_text (mock, "done");
    messages = g_list_append (NULL, user);
    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, &produced, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (tool_result_text (produced), ==, "caf\303\251 ok");
    g_list_free_full (produced, g_object_unref);
    g_list_free (messages);
}

/* Passing NULL must behave exactly like the old entry point, since that
 * is now literally what run() is. */
static void
test_executor_run_full_null_out_is_plain_run (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("hello");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = NULL;

    ai_mock_provider_push_text (mock, "same answer");
    messages = g_list_append (NULL, user);

    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, NULL, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (reply, ==, "same answer");
    g_list_free (messages);
}

/* On failure the caller gets NULL and no out parameter to remember to
 * free -- a half-finished exchange is not something to graft onto a
 * conversation that is about to be abandoned. */
static void
test_executor_run_full_error_clears_out (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("hello");
    g_autoptr (GError) error = NULL;
    gchar *reply = NULL;
    GList *messages = NULL;
    GList *produced = (GList *) 0x1; /* must be overwritten, not read */

    ai_mock_provider_push_error (mock, "the sky fell in");
    messages = g_list_append (NULL, user);

    reply = ai_tool_executor_run_full (exec, AI_PROVIDER (mock), messages,
                                       NULL, 0, NULL, &produced, &error);

    g_assert_null (reply);
    g_assert_nonnull (error);
    g_assert_null (produced);
    g_list_free (messages);
}

typedef struct
{
    GMainLoop *loop;
    gchar     *reply;
    GError    *error;
    gint64     done_us;
} AbandonRun;

static void
on_abandon_run (GObject *source, GAsyncResult *result, gpointer data)
{
    AbandonRun *run = data;

    run->reply = ai_tool_executor_run_finish (AI_TOOL_EXECUTOR (source),
                                              result, &run->error);
    run->done_us = g_get_monotonic_time ();
    g_main_loop_quit (run->loop);
}

static gboolean
cancel_soon (gpointer data)
{
    g_cancellable_cancel (data);
    return G_SOURCE_REMOVE;
}

static gboolean
quit_loop (gpointer data)
{
    g_main_loop_quit (data);
    return G_SOURCE_REMOVE;
}

/*
 * A cancelled run ends when it is cancelled, not when the provider gets
 * round to answering.
 *
 * The mock ignores its cancellable and replies two seconds later, which is
 * what a provider slow to unwind looks like. The run has to return
 * CANCELLED long before that, the executor has to take a second run in the
 * meantime, and the late reply has to land on nothing.
 */
static void
test_executor_cancel_does_not_wait_for_provider (void)
{
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new_empty ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("hello");
    g_autoptr (GCancellable) cancel = g_cancellable_new ();
    g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
    AbandonRun first = { 0 };
    AbandonRun second = { 0 };
    GList *messages = g_list_append (NULL, user);
    gint64 started = g_get_monotonic_time ();

    first.loop = second.loop = loop;
    ai_mock_provider_set_delay_ms (mock, 2000);
    ai_mock_provider_push_text (mock, "too late");
    ai_tool_executor_run_async (exec, AI_PROVIDER (mock), messages, NULL, 0, 0,
                                cancel, on_abandon_run, &first);
    g_timeout_add (50, cancel_soon, cancel);
    g_main_loop_run (loop);

    g_assert_null (first.reply);
    g_assert_error (first.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpint (first.done_us - started, <, 1000000);

    ai_mock_provider_set_delay_ms (mock, 0);
    ai_mock_provider_push_text (mock, "on time");
    ai_tool_executor_run_async (exec, AI_PROVIDER (mock), messages, NULL, 0, 0,
                                NULL, on_abandon_run, &second);
    g_main_loop_run (loop);
    g_assert_no_error (second.error);
    g_assert_cmpstr (second.reply, ==, "on time");

    /* Let the abandoned reply arrive; it must change nothing. */
    g_timeout_add (2300, quit_loop, loop);
    g_main_loop_run (loop);
    g_assert_cmpstr (second.reply, ==, "on time");

    g_free (first.reply);
    g_clear_error (&first.error);
    g_free (second.reply);
    g_list_free (messages);
}

/* A tool that cancels the run it is part of, as a person pressing Stop
 * while the tool works does. */
static gchar *
cancel_from_tool (
    AiToolUse     *tool_use,
    GCancellable  *cancellable,
    GError       **error,
    gpointer       user_data
){
    (void)tool_use;
    (void)cancellable;
    (void)error;

    g_cancellable_cancel (G_CANCELLABLE (user_data));
    return g_strdup ("stopped halfway");
}

/*
 * A turn cancelled inside a tool sends the provider nothing more.
 *
 * The executor used to send the tool's result as the next request and
 * only then notice the cancel and abandon the reply: a paid request
 * nobody would read, and with a scripted provider the reply meant for the
 * *next* turn was consumed by it (VENTURE #403).  The second scripted
 * reply must still be queued afterwards -- the call count says no request
 * went out -- and the run must end CANCELLED, both synchronously and
 * asynchronously.
 */
static void
test_executor_cancel_in_tool_sends_nothing (gconstpointer data)
{
    gboolean sync = GPOINTER_TO_INT (data);
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new_empty ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("do the thing");
    g_autoptr (GCancellable) cancel = g_cancellable_new ();
    g_autoptr (AiTool) tool = ai_tool_new ("halt", "Stops the run");
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = g_list_append (NULL, user);

    ai_tool_executor_register_callback (exec, tool, cancel_from_tool,
                                        g_object_ref (cancel), g_object_unref);
    ai_mock_provider_push_tool_use (mock, "halt", "{}");
    ai_mock_provider_push_text (mock, "meant for the next turn");

    if (sync)
        reply = ai_tool_executor_run (exec, AI_PROVIDER (mock), messages, NULL,
                                      0, cancel, &error);
    else
    {
        g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
        AbandonRun run = { 0 };

        run.loop = loop;
        ai_tool_executor_run_async (exec, AI_PROVIDER (mock), messages, NULL,
                                    0, 0, cancel, on_abandon_run, &run);
        g_main_loop_run (loop);
        reply = run.reply;
        error = run.error;
    }

    g_assert_null (reply);
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint (ai_mock_provider_get_call_count (mock), ==, 1);

    /* The scripted reply is still there for the next run to take. */
    g_clear_error (&error);
    reply = ai_tool_executor_run (exec, AI_PROVIDER (mock), messages, NULL,
                                  0, NULL, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (reply, ==, "meant for the next turn");
    g_assert_cmpuint (ai_mock_provider_get_call_count (mock), ==, 2);

    g_list_free (messages);
}

/*
 * A run started with a cancellable that is already cancelled makes no
 * request at all, and still ends CANCELLED.
 */
static void
test_executor_precancelled_sends_nothing (gconstpointer data)
{
    gboolean sync = GPOINTER_TO_INT (data);
    g_autoptr (AiToolExecutor) exec = ai_tool_executor_new_empty ();
    g_autoptr (AiMockProvider) mock = ai_mock_provider_new ();
    g_autoptr (AiMessage) user = ai_message_new_user ("hello");
    g_autoptr (GCancellable) cancel = g_cancellable_new ();
    g_autoptr (GError) error = NULL;
    g_autofree gchar *reply = NULL;
    GList *messages = g_list_append (NULL, user);

    ai_mock_provider_push_text (mock, "unasked");
    g_cancellable_cancel (cancel);

    if (sync)
        reply = ai_tool_executor_run (exec, AI_PROVIDER (mock), messages, NULL,
                                      0, cancel, &error);
    else
    {
        g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
        AbandonRun run = { 0 };

        run.loop = loop;
        ai_tool_executor_run_async (exec, AI_PROVIDER (mock), messages, NULL,
                                    0, 0, cancel, on_abandon_run, &run);
        g_main_loop_run (loop);
        reply = run.reply;
        error = run.error;
    }

    g_assert_null (reply);
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_cmpuint (ai_mock_provider_get_call_count (mock), ==, 0);

    g_list_free (messages);
}

/*
 * ai_tool_executor_new_empty() must hand the model nothing at all.
 *
 * The difference matters more than it looks: the default constructor
 * includes `bash`, `read`, `write` and `edit`. An application that wants
 * the model confined to its own tools starts empty, so this test pins the
 * guarantee it depends on -- and the companion below pins the other half,
 * that an unadvertised built-in genuinely does not run.
 */
static void
test_new_empty_has_no_tools (void)
{
    g_autoptr(AiToolExecutor) empty = ai_tool_executor_new_empty ();
    g_autoptr(AiToolExecutor) full = ai_tool_executor_new ();
    GList *l;

    g_assert_null (ai_tool_executor_get_tools (empty));

    /* And the default really does carry the dangerous ones, which is why
     * the empty constructor exists. */
    g_assert_nonnull (ai_tool_executor_get_tools (full));

    for (l = ai_tool_executor_get_tools (full); l != NULL; l = l->next)
    {
        if (g_strcmp0 (ai_tool_get_name (AI_TOOL (l->data)), "bash") == 0)
        {
            break;
        }
    }

    g_assert_nonnull (l);
}

/*
 * The tool list is the grant.
 *
 * A built-in dispatches only while the executor advertises it. Without
 * that, `task`'s allowlist would be decoration: an agent whose tools:
 * omits bash would still be able to call bash, because the dispatch table
 * is global.
 */
static void
test_unadvertised_builtin_does_not_run (void)
{
    g_autoptr(AiToolExecutor) empty = ai_tool_executor_new_empty ();
    g_autoptr(AiToolUse)      use = NULL;
    g_autoptr(JsonBuilder)    builder = json_builder_new ();
    g_autoptr(JsonNode)       input = NULL;
    g_autofree gchar         *result = NULL;
    GError                   *error = NULL;

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "command");
    json_builder_add_string_value (builder, "echo SHOULD_NOT_RUN");
    json_builder_end_object (builder);
    input = json_builder_get_root (builder);

    use = ai_tool_use_new ("id-1", "bash", input);

    result = ai_tool_executor_execute (empty, use, NULL, &error);

    g_assert_null (result);
    g_assert_nonnull (error);
    g_clear_error (&error);
}

/* Does the executor advertise a tool by this name? */
static gboolean
tool_list_contains (AiToolExecutor *executor, const gchar *name)
{
    GList *l;

    for (l = ai_tool_executor_get_tools (executor); l != NULL; l = l->next)
    {
        if (g_strcmp0 (ai_tool_get_name (AI_TOOL (l->data)), name) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * The compatibility guarantee, stated as an assertion.
 *
 * An executor with no resource registry offers exactly the tools it
 * always has; a registry is what adds `task` and `skill`.
 */
static void
test_registry_adds_exactly_two_tools (void)
{
    g_autoptr(AiToolExecutor)     executor = ai_tool_executor_new ();
    g_autoptr(AiResourceRegistry) registry = ai_resource_registry_new ();
    guint                         before;
    guint                         after;

    before = g_list_length (ai_tool_executor_get_tools (executor));

    g_assert_null (ai_tool_executor_get_resource_registry (executor));
    g_assert_false (tool_list_contains (executor, "task"));

    ai_tool_executor_set_resource_registry (executor, registry);
    after = g_list_length (ai_tool_executor_get_tools (executor));

    g_assert_cmpuint (after, ==, before + 2);
    g_assert_true (tool_list_contains (executor, "task"));
    g_assert_true (tool_list_contains (executor, "skill"));
    g_assert_true (ai_tool_executor_get_resource_registry (executor) ==
                   registry);

    /* And clearing it takes them away again. */
    ai_tool_executor_set_resource_registry (executor, NULL);
    g_assert_cmpuint (g_list_length (ai_tool_executor_get_tools (executor)),
                      ==, before);
}

/*
 * The same guarantee for background agents.
 *
 * An executor that was not handed an #AiBrigade offers exactly the tools
 * it always has --- the model cannot start work that outlives the turn
 * unless the application deliberately arranged for it to be able to.
 */
static void
test_brigade_adds_exactly_six_tools (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(AiBrigade)      brigade = ai_brigade_new ();
    guint                     before;
    guint                     after;

    before = g_list_length (ai_tool_executor_get_tools (executor));

    g_assert_null (ai_tool_executor_get_brigade (executor));
    g_assert_false (tool_list_contains (executor, "agent_spawn"));

    ai_tool_executor_set_brigade (executor, brigade);
    after = g_list_length (ai_tool_executor_get_tools (executor));

    g_assert_cmpuint (after, ==, before + 6);
    g_assert_true (tool_list_contains (executor, "agent_spawn"));
    g_assert_true (tool_list_contains (executor, "agent_status"));
    g_assert_true (tool_list_contains (executor, "agent_result"));
    g_assert_true (tool_list_contains (executor, "agent_wait"));
    g_assert_true (tool_list_contains (executor, "agent_cancel"));
    g_assert_true (tool_list_contains (executor, "agent_send"));
    g_assert_true (ai_tool_executor_get_brigade (executor) == brigade);

    ai_tool_executor_set_brigade (executor, NULL);
    g_assert_cmpuint (g_list_length (ai_tool_executor_get_tools (executor)),
                      ==, before);
}

/*
 * Neither dependency set: the tool list is untouched by any of this.
 *
 * Stated separately from the two above because it is the claim an
 * existing embedder cares about, and it should fail by name if either
 * group ever starts registering itself by default.
 */
static void
test_a_plain_executor_gains_nothing (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();

    g_assert_false (tool_list_contains (executor, "task"));
    g_assert_false (tool_list_contains (executor, "skill"));
    g_assert_false (tool_list_contains (executor, "agent_spawn"));
    g_assert_false (tool_list_contains (executor, "agent_status"));
    g_assert_false (tool_list_contains (executor, "agent_result"));
    g_assert_false (tool_list_contains (executor, "agent_wait"));
    g_assert_false (tool_list_contains (executor, "agent_cancel"));
    g_assert_false (tool_list_contains (executor, "agent_send"));
}

static gchar *
stub_callback (AiToolUse    *tool_use,
               GCancellable *cancellable,
               GError      **error,
               gpointer      user_data)
{
    return g_strdup ("{}");
}

/*
 * Registering onto an empty executor yields exactly one tool: the host's.
 */
static void
test_new_empty_registers_only_host_tools (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty ();
    g_autoptr(AiTool) tool = ai_tool_new ("app_query", "The app's own tool");
    GList *tools;

    ai_tool_executor_register_callback (executor, tool, stub_callback, NULL,
                                        NULL);

    tools = ai_tool_executor_get_tools (executor);
    g_assert_cmpint ((gint) g_list_length (tools), ==, 1);
    g_assert_cmpstr (ai_tool_get_name (AI_TOOL (tools->data)), ==, "app_query");
}

/* Editing a text prefix must not silently discard the rest of a binary file. */
static void
test_edit_embedded_nul (void)
{
    const gchar original[] = "alpha\0valuable tail";
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(AiToolUse) use = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *result = NULL;
    g_autofree gchar *after = NULL;
    gsize length;
    gint fd;

    fd = g_file_open_tmp ("ai-edit-nul-XXXXXX", &path, &error);
    g_assert_no_error (error);
    close (fd);
    g_assert_true (g_file_set_contents (path, original, sizeof original - 1, &error));
    g_assert_no_error (error);
    json = g_strdup_printf ("{\"path\":\"%s\",\"old_string\":\"alpha\","
                            "\"new_string\":\"beta\"}", path);
    use = make_tool_use ("edit", json);
    result = ai_tool_executor_execute (executor, use, NULL, &error);

    g_assert_null (result);
    g_assert_error (error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
    g_clear_error (&error);
    g_assert_true (g_file_get_contents (path, &after, &length, &error));
    g_assert_no_error (error);
    g_assert_cmpmem (after, length, original, sizeof original - 1);
    g_unlink (path);
}

/* A directory link back to the root must not duplicate every search result. */
static void
test_search_directory_loop (gconstpointer data)
{
    const gchar *tool = data;
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(AiToolUse) use = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("ai-search-loop-XXXXXX", &error);
    g_autofree gchar *file = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *result = NULL;
    g_autofree gchar *expected = NULL;

    g_assert_no_error (error);
    file = g_build_filename (dir, "file.txt", NULL);
    link = g_build_filename (dir, "loop", NULL);
    g_assert_true (g_file_set_contents (file, "needle\n", -1, &error));
    g_assert_no_error (error);
    g_assert_cmpint (symlink (".", link), ==, 0);
    json = g_strdup_printf ("{\"path\":\"%s\",\"pattern\":\"%s\"}",
                            dir, g_str_equal (tool, "glob") ? "*.txt" : "needle");
    use = make_tool_use (tool, json);
    result = ai_tool_executor_execute (executor, use, NULL, &error);
    g_assert_no_error (error);
    if (g_str_equal (tool, "glob"))
        expected = g_strdup_printf ("%s\n", file);
    else
        expected = g_strdup_printf ("%s:1: needle\n", file);
    g_assert_cmpstr (result, ==, expected);
    g_unlink (link);
    g_unlink (file);
    g_rmdir (dir);
}

/*
 * A walk must not descend into a mount point below its root. With no path
 * the walk starts in the working directory, which in an editor is $HOME, and
 * an sshfs mount there blocked the thread in the kernel where neither the
 * cancellable nor SIGKILL could reach it. The mount table is faked through
 * AI_GLIB_MOUNTINFO so the test needs no root. Naming the mount point as the
 * path still searches it: the boundary is for walks, not for requests.
 */
static void
test_search_skips_mounts (gconstpointer data)
{
    const gchar *tool = data;
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("ai-search-mount-XXXXXX", &error);
    g_autofree gchar *real = NULL;
    g_autofree gchar *mnt = NULL;
    g_autofree gchar *real_mnt = NULL;
    g_autofree gchar *table = NULL;
    g_autofree gchar *table_text = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *inside = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *result = NULL;
    g_autofree gchar *note = NULL;
    g_autoptr(AiToolUse) use = NULL;
    const gchar *pattern;

    g_assert_no_error (error);
    pattern = g_str_equal (tool, "glob") ? "*.txt" : "needle";
    real     = realpath (dir, NULL);
    mnt      = g_build_filename (dir, "nas mount", NULL);
    real_mnt = g_build_filename (real, "nas\\040mount", NULL);
    table    = g_build_filename (dir, "mountinfo", NULL);
    outside  = g_build_filename (dir, "here.txt", NULL);
    inside   = g_build_filename (mnt, "there.txt", NULL);
    g_assert_cmpint (g_mkdir (mnt, 0700), ==, 0);
    g_assert_true (g_file_set_contents (outside, "needle\n", -1, NULL));
    g_assert_true (g_file_set_contents (inside, "needle\n", -1, NULL));
    table_text = g_strdup_printf (
        "22 1 0:21 / / rw - btrfs /dev/root rw\n"
        "90 22 0:77 / %s rw,nosuid - fuse.sshfs nas:/ rw\n", real_mnt);
    g_assert_true (g_file_set_contents (table, table_text, -1, NULL));
    g_setenv ("AI_GLIB_MOUNTINFO", table, TRUE);

    /* The walk from the root finds the file beside the mount, not in it,
     * and says which mount it left out. */
    json = g_strdup_printf ("{\"path\":\"%s\",\"pattern\":\"%s\"}", dir, pattern);
    use = make_tool_use (tool, json);
    result = ai_tool_executor_execute (executor, use, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (strstr (result, "here.txt"));
    g_assert_null (strstr (result, "there.txt"));
    note = g_strdup_printf ("[mount point: %s]", mnt);
    g_assert_nonnull (strstr (result, note));

    /* Asked for by name, the mount is searched. */
    g_clear_pointer (&json, g_free);
    g_clear_pointer (&result, g_free);
    g_clear_object (&use);
    json = g_strdup_printf ("{\"path\":\"%s\",\"pattern\":\"%s\"}", mnt, pattern);
    use = make_tool_use (tool, json);
    result = ai_tool_executor_execute (executor, use, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (strstr (result, "there.txt"));
    g_assert_null (strstr (result, "[mount point:"));

    g_unsetenv ("AI_GLIB_MOUNTINFO");
    g_unlink (inside);
    g_unlink (outside);
    g_unlink (table);
    g_rmdir (mnt);
    g_rmdir (dir);
}

/* A walk stops descending at a fixed depth and says so, instead of
 * following a pathological tree all the way down. */
static void
test_search_depth_limit (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("ai-search-deep-XXXXXX", &error);
    g_autoptr(GPtrArray) levels = g_ptr_array_new_with_free_func (g_free);
    g_autofree gchar *shallow = NULL;
    g_autofree gchar *deep = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *result = NULL;
    g_autoptr(AiToolUse) use = NULL;
    gchar *cur;
    gint i;

    g_assert_no_error (error);
    cur = g_strdup (dir);
    for (i = 0; i < 70; i++)
    {
        gchar *next = g_build_filename (cur, "d", NULL);

        g_assert_cmpint (g_mkdir (next, 0700), ==, 0);
        g_ptr_array_add (levels, cur);
        cur = next;
        if (i == 2)
            shallow = g_build_filename (cur, "shallow.txt", NULL);
    }
    g_ptr_array_add (levels, cur);
    deep = g_build_filename (cur, "deep.txt", NULL);
    g_assert_true (g_file_set_contents (shallow, "x", -1, NULL));
    g_assert_true (g_file_set_contents (deep, "x", -1, NULL));

    json = g_strdup_printf ("{\"path\":\"%s\",\"pattern\":\"*.txt\"}", dir);
    use = make_tool_use ("glob", json);
    result = ai_tool_executor_execute (executor, use, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (strstr (result, "shallow.txt"));
    g_assert_null (strstr (result, "deep.txt"));
    g_assert_nonnull (strstr (result, "levels below"));

    g_unlink (deep);
    g_unlink (shallow);
    for (i = (gint) levels->len - 1; i >= 0; i--)
        g_rmdir (levels->pdata[i]);
}

/* is_builtin is what lets a host run a call off its own thread: true for an
 * advertised built-in, false once a callback overrides it, false for a
 * name the executor does not offer. */
static gchar *
override_glob (AiToolUse *use, GCancellable *cancellable,
               GError **error, gpointer user_data)
{
    return g_strdup ("overridden");
}

static void
test_is_builtin (void)
{
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(AiToolExecutor) empty = ai_tool_executor_new_empty ();
    g_autoptr(AiTool) tool = ai_tool_new ("glob", "overridden glob");

    g_assert_true (ai_tool_executor_is_builtin (executor, "glob"));
    g_assert_true (ai_tool_executor_is_builtin (executor, "bash"));
    g_assert_false (ai_tool_executor_is_builtin (executor, "no_such_tool"));
    g_assert_false (ai_tool_executor_is_builtin (executor, NULL));
    g_assert_false (ai_tool_executor_is_builtin (empty, "glob"));

    ai_tool_executor_register_callback (executor, tool, override_glob, NULL, NULL);
    g_assert_false (ai_tool_executor_is_builtin (executor, "glob"));
}

typedef struct
{
    GCancellable *cancellable;
    const gchar *ready_path;
} BashCancel;

static gpointer
cancel_running_bash (gpointer data)
{
    BashCancel *cancel = data;
    gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;

    while (!g_file_test (cancel->ready_path, G_FILE_TEST_EXISTS))
    {
        g_assert_cmpint (g_get_monotonic_time (), <, deadline);
        g_usleep (1000);
    }
    g_cancellable_cancel (cancel->cancellable);
    return NULL;
}

static void
test_bash_cancellation (gconstpointer data)
{
    gboolean precancelled = GPOINTER_TO_INT (data);
    g_autoptr(AiToolExecutor) executor = ai_tool_executor_new ();
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) input = json_node_new (JSON_NODE_OBJECT);
    JsonObject *object = json_object_new ();
    g_autoptr(AiToolUse) use = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("ai-bash-cancel-XXXXXX", &error);
    g_autofree gchar *ready = NULL;
    g_autofree gchar *marker = NULL;
    g_autofree gchar *result = NULL;
    GThread *thread = NULL;
    BashCancel cancel;

    g_assert_no_error (error);
    ready = g_build_filename (dir, "ready", NULL);
    marker = g_build_filename (dir, "survived", NULL);
    ai_tool_executor_set_working_directory (executor, dir);
    json_object_set_string_member (object, "command",
        "printf ready > ready; sleep 0.3; printf survived > survived");
    json_node_take_object (input, object);
    use = ai_tool_use_new ("cancel-test", "bash", input);

    cancel.cancellable = cancellable;
    cancel.ready_path = ready;
    if (precancelled)
        g_cancellable_cancel (cancellable);
    else
        thread = g_thread_new ("cancel-bash", cancel_running_bash, &cancel);

    result = ai_tool_executor_execute (executor, use, cancellable, &error);
    if (thread != NULL)
        g_thread_join (thread);
    g_assert_null (result);
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

    /* Give an incorrectly surviving shell time to perform its side effect. */
    g_usleep (600 * 1000);
    g_assert_false (g_file_test (marker, G_FILE_TEST_EXISTS));
    if (precancelled)
        g_assert_false (g_file_test (ready, G_FILE_TEST_EXISTS));
    g_unlink (ready);
    g_rmdir (dir);
}

int
main (
    int   argc,
    char *argv[]
){
    g_test_init (&argc, &argv, NULL);
    g_test_add_data_func ("/ai-glib/tool-executor/bash/cancel-running", GINT_TO_POINTER (FALSE), test_bash_cancellation);
    g_test_add_data_func ("/ai-glib/tool-executor/bash/precancelled", GINT_TO_POINTER (TRUE), test_bash_cancellation);

    g_test_add_func ("/ai-glib/tool-executor/edit-embedded-nul", test_edit_embedded_nul);
    g_test_add_data_func ("/ai-glib/tool-executor/glob-directory-loop", "glob", test_search_directory_loop);
    g_test_add_data_func ("/ai-glib/tool-executor/grep-directory-loop", "grep", test_search_directory_loop);
    g_test_add_data_func ("/ai-glib/tool-executor/glob-skips-mounts", "glob", test_search_skips_mounts);
    g_test_add_data_func ("/ai-glib/tool-executor/grep-skips-mounts", "grep", test_search_skips_mounts);
    g_test_add_func ("/ai-glib/tool-executor/search-depth-limit", test_search_depth_limit);
    g_test_add_func ("/ai-glib/tool-executor/is-builtin", test_is_builtin);

    g_test_add_func ("/ai-glib/tool-executor/new",
                     test_executor_new);
    g_test_add_func ("/ai-glib/tool-executor/web-fetch-params",
                     test_executor_web_fetch_params);
    g_test_add_func ("/ai-glib/tool-executor/bash/echo",
                     test_executor_bash_echo);
    g_test_add_func ("/ai-glib/tool-executor/bash/exit-code",
                     test_executor_bash_exit_code);
    g_test_add_func ("/ai-glib/tool-executor/bash/binary-output",
                     test_executor_bash_binary_output);
    g_test_add_func ("/ai-glib/tool-executor/read-write",
                     test_executor_read_write);
    g_test_add_func ("/ai-glib/tool-executor/read/ranges",
                     test_executor_read_ranges);
    g_test_add_func ("/ai-glib/tool-executor/edit",
                     test_executor_edit);
    g_test_add_func ("/ai-glib/tool-executor/glob",
                     test_executor_glob);
    g_test_add_func ("/ai-glib/tool-executor/grep-skips-special-files",
                     test_executor_grep_skips_special_files);
    g_test_add_data_func ("/ai-glib/tool-executor/glob-cancelled", "glob",
                          test_executor_search_cancelled);
    g_test_add_data_func ("/ai-glib/tool-executor/grep-cancelled", "grep",
                          test_executor_search_cancelled);
    g_test_add_func ("/ai-glib/tool-executor/grep",
                     test_executor_grep);
    g_test_add_func ("/ai-glib/tool-executor/ls",
                     test_executor_ls);
    g_test_add_func ("/ai-glib/tool-executor/web-search-no-provider",
                     test_executor_web_search_no_provider);
    g_test_add_func ("/ai-glib/tool-executor/unknown-tool",
                     test_executor_unknown_tool);
    g_test_add_func ("/ai-glib/tool-executor/register-callback",
                     test_executor_register_callback);
    g_test_add_func ("/ai-glib/tool-executor/new-empty/has-no-tools",
                     test_new_empty_has_no_tools);
    g_test_add_func ("/ai-glib/tool-executor/new-empty/only-host-tools",
                     test_new_empty_registers_only_host_tools);
    g_test_add_func ("/ai-glib/tool-executor/unadvertised-builtin",
                     test_unadvertised_builtin_does_not_run);
    g_test_add_func ("/ai-glib/tool-executor/registry-adds-tools",
                     test_registry_adds_exactly_two_tools);
    g_test_add_func ("/ai-glib/tool-executor/brigade-adds-six",
                     test_brigade_adds_exactly_six_tools);
    g_test_add_func ("/ai-glib/tool-executor/plain-gains-nothing",
                     test_a_plain_executor_gains_nothing);
    g_test_add_func ("/ai-glib/tool-executor/run-full/new-messages",
                     test_executor_run_full_returns_new_messages);
    g_test_add_data_func ("/ai-glib/tool-executor/run-full/caps-tool-output-default",
                          GUINT_TO_POINTER (G_MAXUINT), test_executor_caps_tool_output);
    g_test_add_data_func ("/ai-glib/tool-executor/run-full/caps-tool-output-4k",
                          GUINT_TO_POINTER (4096), test_executor_caps_tool_output);
    g_test_add_func ("/ai-glib/tool-executor/run-full/small-output-untouched",
                     test_executor_small_output_untouched);
    g_test_add_func ("/ai-glib/tool-executor/run-full/tool-results",
                     test_executor_run_full_includes_tool_results);
    g_test_add_func ("/ai-glib/tool-executor/run-full/null-out",
                     test_executor_run_full_null_out_is_plain_run);
    g_test_add_func ("/ai-glib/tool-executor/run-full/error-clears-out",
                     test_executor_run_full_error_clears_out);
    g_test_add_func ("/ai-glib/tool-executor/cancel-does-not-wait-for-provider",
                     test_executor_cancel_does_not_wait_for_provider);
    g_test_add_data_func ("/ai-glib/tool-executor/cancel-in-tool-sends-nothing/sync",
                          GINT_TO_POINTER (TRUE),
                          test_executor_cancel_in_tool_sends_nothing);
    g_test_add_data_func ("/ai-glib/tool-executor/cancel-in-tool-sends-nothing/async",
                          GINT_TO_POINTER (FALSE),
                          test_executor_cancel_in_tool_sends_nothing);
    g_test_add_data_func ("/ai-glib/tool-executor/precancelled-sends-nothing/sync",
                          GINT_TO_POINTER (TRUE),
                          test_executor_precancelled_sends_nothing);
    g_test_add_data_func ("/ai-glib/tool-executor/precancelled-sends-nothing/async",
                          GINT_TO_POINTER (FALSE),
                          test_executor_precancelled_sends_nothing);

    return g_test_run ();
}
