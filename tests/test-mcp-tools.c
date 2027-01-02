/*
 * test-mcp-tools.c - MCP servers as executor tools, over stdio
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Driven against tests/fixtures/fake-mcp-server.bash, a real child
 * process, so the spawn, the pipes and the kill are the real ones.  HOME
 * and every XDG directory are a temporary one: nothing here may read or
 * write the developer's own configuration or approvals.
 */

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "test-last-ref.h"
#include "mcp/ai-mcp-types-private.h"

static gchar *sandbox;
static gchar *server_path;

static const gchar *BASIC_TOOLS =
	"[{\"name\":\"echo\",\"description\":\"Says it back\",\"inputSchema\":{\"type\":\"object\","
	"\"properties\":{\"text\":{\"anyOf\":[{\"type\":\"string\"},{\"$ref\":\"#/$defs/t\"}]}},"
	"\"$defs\":{\"t\":{\"type\":\"integer\"}},\"required\":[\"text\"],\"additionalProperties\":false},"
	"\"annotations\":{\"readOnlyHint\":true,\"openWorldHint\":true}},"
	"{\"name\":\"fail\",\"inputSchema\":{\"type\":\"object\"}},"
	"{\"name\":\"picture\"},{\"name\":\"structured\"},{\"name\":\"environment\"},{\"name\":\"where\"},"
	"{\"name\":\"hang\"},{\"name\":\"die\"},{\"name\":\"garbage\"},{\"name\":\"shapes\"},{\"name\":\"noresult\"},"
	"{\"name\":\"refuse\"},{\"name\":\"flood\"},{\"name\":\"junk\"},{\"name\":\"change\"},{\"name\":\"ask\"}]";

/* ------------------------------------------------------------------ */

typedef struct
{
	gchar          *dir;       /* the project */
	gchar          *data;      /* FAKE_MCP_DIR */
	AiMcpTools     *tools;
	AiToolExecutor *executor;
} Fixture;

static void
put(const Fixture *f, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(f->data, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
get(const Fixture *f, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(f->data, name, NULL);
	gchar *text = NULL;

	return g_file_get_contents(path, &text, NULL, NULL) ? text : g_strdup("");
}

static gchar *
user_config(void)
{
	return g_build_filename(g_get_user_config_dir(), "ai-glib", "mcp.json", NULL);
}

static void
write_json(const gchar *path, const gchar *json)
{
	g_autofree gchar *dir = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, json, -1, NULL));
}

/* The fake as the person's own server "fake", in @mode. */
static void
configure(Fixture *f, const gchar *mode)
{
	g_autofree gchar *path = user_config();
	g_autofree gchar *json = g_strdup_printf(
		"{\"mcpServers\":{\"fake\":{\"command\":\"%s\",\"env\":{\"FAKE_MCP_DIR\":\"%s\",\"FAKE_MCP_MODE\":\"%s\"}}}}",
		server_path, f->data, mode);

	write_json(path, json);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autofree gchar *config = user_config();
	g_autofree gchar *decisions = g_build_filename(g_get_user_state_dir(), "ai-glib", "mcp", "decisions.json", NULL);

	(void)data;

	g_unlink(config);
	g_unlink(decisions);
	f->dir = g_dir_make_tmp("mcp-project-XXXXXX", NULL);
	f->data = g_dir_make_tmp("mcp-data-XXXXXX", NULL);
	put(f, "tools.json", BASIC_TOOLS);
	put(f, "page.html", "<p>hi</p>");
	f->tools = ai_mcp_tools_new(f->dir);
	f->executor = ai_tool_executor_new_empty();
	ai_mcp_tools_set_executor(f->tools, f->executor);
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
	(void)source;
	*(GAsyncResult **)data = g_object_ref(result);
}

static void
wait_for(GAsyncResult **result)
{
	while (*result == NULL)
		g_main_context_iteration(NULL, TRUE);
}

static void
start(Fixture *f)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	ai_mcp_tools_start_async(f->tools, NULL, on_done, &result);
	wait_for(&result);
	g_assert_true(ai_mcp_tools_start_finish(f->tools, result, &error));
	g_assert_no_error(error);
}

static void
shut_down(Fixture *f)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	ai_mcp_tools_shutdown_async(f->tools, NULL, on_done, &result);
	wait_for(&result);
	g_assert_true(ai_mcp_tools_shutdown_finish(f->tools, result, &error));
	g_assert_no_error(error);
}

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
			remove_tree(child);
		else
			g_unlink(child);
	}
	g_rmdir(path);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;

	shut_down(f);
	test_finalize_object(f->tools);
	g_clear_object(&f->executor);
	remove_tree(f->dir);
	remove_tree(f->data);
	g_free(f->dir);
	g_free(f->data);
}

static AiMcpServer *
server_named(Fixture *f, const gchar *name)
{
	GList *list = ai_mcp_tools_list_servers(f->tools);
	AiMcpServer *found = NULL;
	GList *l;

	for (l = list; l != NULL; l = l->next)
		if (found == NULL && g_str_equal(ai_mcp_server_get_name(l->data), name))
			found = ai_mcp_server_ref(l->data);
	g_list_free_full(list, (GDestroyNotify)ai_mcp_server_unref);
	return found;
}

static AiMcpServerState
state_of(Fixture *f, const gchar *name)
{
	g_autoptr(AiMcpServer) server = server_named(f, name);

	g_assert_nonnull(server);
	return ai_mcp_server_get_state(server);
}

static void
wait_state(Fixture *f, const gchar *name, AiMcpServerState state)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (state_of(f, name) != state)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static AiTool *
tool_named(Fixture *f, const gchar *name);

/* The executor follows a state by one turn of the main loop. */
static void
wait_tool(Fixture *f, const gchar *name)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (tool_named(f, name) == NULL)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static AiTool *
tool_named(Fixture *f, const gchar *name)
{
	GList *l;

	for (l = ai_tool_executor_get_tools(f->executor); l != NULL; l = l->next)
		if (g_str_equal(ai_tool_get_name(l->data), name))
			return l->data;
	return NULL;
}

static gchar *
call_full(Fixture *f, const gchar *name, const gchar *input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("call-1", name, input);

	return ai_tool_executor_execute(f->executor, use, cancellable, error);
}

static void
assert_call(Fixture *f, const gchar *name, const gchar *input, const gchar *expected)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = call_full(f, name, input, NULL, &error);

	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, expected);
}

static void
assert_call_fails(Fixture *f, const gchar *name, gint code, const gchar *expected)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = call_full(f, name, "{}", NULL, &error);

	g_assert_null(text);
	g_assert_error(error, AI_ERROR, code);
	if (strstr(error->message, expected) == NULL)
		g_error("'%s' is not in: %s", expected, error->message);
}

/* How often the server was started. */
static guint
starts(const Fixture *f)
{
	g_autofree gchar *text = get(f, "pids.log");
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);

	return g_strv_length(lines) - 1;
}

static gint
first_pid(const Fixture *f, guint index)
{
	g_autofree gchar *text = get(f, "pids.log");
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);

	g_assert_cmpuint(g_strv_length(lines), >, index);
	return (gint)g_ascii_strtoll(lines[index], NULL, 10);
}

/* ------------------------------------------------------------------
 * Names
 * ------------------------------------------------------------------ */

static void
assert_name(const gchar *server, const gchar *tool, const gchar *expected)
{
	g_autofree gchar *name = ai_mcp_exposed_name(server, tool);
	gsize i;

	if (expected != NULL)
		g_assert_cmpstr(name, ==, expected);
	g_assert_cmpuint(strlen(name), <=, 64);
	g_assert_true(g_ascii_isalpha(name[0]) || name[0] == '_');
	for (i = 0; name[i] != '\0'; i++)
		g_assert_true(g_ascii_isalnum(name[i]) || name[i] == '_' || name[i] == '-');
}

static void
assert_distinct(const gchar *s1, const gchar *t1, const gchar *s2, const gchar *t2)
{
	g_autofree gchar *one = ai_mcp_exposed_name(s1, t1);
	g_autofree gchar *two = ai_mcp_exposed_name(s2, t2);

	g_assert_cmpstr(one, !=, two);
}

static void
test_names(void)
{
	g_autofree gchar *long_a = g_strnfill(120, 'a');
	g_autofree gchar *long_b = g_strconcat(long_a, "b", NULL);

	assert_name("github", "create-issue", "github__create-issue");
	assert_name("1password", "get", NULL);
	assert_name("my server", "do.it", NULL);
	assert_name("s", long_a, NULL);
	assert_name("caf\xc3\xa9", "\xe2\x82\xac", NULL);

	assert_distinct("s", "a.b", "s", "a_b");
	assert_distinct("s", "a.b", "s", "a/b");
	assert_distinct("s", long_a, "s", long_b);
	assert_distinct("a__b", "c", "a", "b__c");
	assert_distinct("a_", "b", "a", "_b");
}

/* ------------------------------------------------------------------
 * Ordinary use
 * ------------------------------------------------------------------ */

static void
test_lists_and_calls(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) server = NULL;
	g_autoptr(JsonNode) schema = NULL;
	g_autofree gchar *schema_text = NULL;
	g_autofree gchar *server_name = NULL;
	g_autofree gchar *tool_name = NULL;
	g_autofree gchar *hint = NULL;
	g_autofree gchar *real = NULL;
	AiMcpHints hints = AI_MCP_HINT_NONE;
	(void)data;

	configure(f, "normal");
	start(f);

	server = server_named(f, "fake");
	g_assert_cmpint(ai_mcp_server_get_state(server), ==, AI_MCP_SERVER_READY);
	g_assert_cmpuint(ai_mcp_server_get_n_tools(server), ==, 16);
	g_assert_cmpstr(ai_mcp_server_get_version(server), ==, "fake 1.2");
	g_assert_true(ai_mcp_server_get_trusted(server));
	g_assert_null(ai_mcp_server_get_error(server));
	g_assert_true(g_str_has_suffix(ai_mcp_server_get_source(server), "ai-glib/mcp.json"));

	/* The schema goes through whole: anyOf, $defs and all. */
	g_assert_nonnull(tool_named(f, "fake__echo"));
	schema = ai_tool_get_parameters_json(tool_named(f, "fake__echo"));
	schema_text = json_to_string(schema, FALSE);
	g_assert_nonnull(strstr(schema_text, "\"$ref\":\"#/$defs/t\""));
	g_assert_nonnull(strstr(schema_text, "\"additionalProperties\":false"));

	assert_call(f, "fake__echo", "{\"text\":\"hello\"}", "echo says hello");
	assert_call(f, "fake__structured", "{}", "{\"total\":7}");
	real = g_canonicalize_filename(f->dir, NULL);
	assert_call(f, "fake__where", "{}", real);

	g_assert_true(ai_mcp_tools_lookup_tool(f->tools, "fake__echo", &server_name, &tool_name, &hints));
	g_assert_cmpstr(server_name, ==, "fake");
	g_assert_cmpstr(tool_name, ==, "echo");
	g_assert_cmpint(hints, ==, AI_MCP_HINT_READ_ONLY | AI_MCP_HINT_OPEN_WORLD);
	hint = ai_mcp_tools_dup_hint_text(f->tools, "fake__echo");
	g_assert_cmpstr(hint, ==,
		"echo of MCP server 'fake', which says it changes nothing, reaches outside services (not verified)");
	g_assert_false(ai_mcp_tools_lookup_tool(f->tools, "bash", NULL, NULL, NULL));

	/* Gone with the object. */
	shut_down(f);
	g_assert_null(ai_tool_executor_get_tools(f->executor));
}

/* A tool result is text; isError is an error that keeps its words. */
static void
test_results(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	GList *images;
	(void)data;

	configure(f, "normal");
	start(f);

	assert_call_fails(f, "fake__fail", AI_ERROR_TOOL_ERROR, "disk is full");
	assert_call_fails(f, "fake__refuse", AI_ERROR_TOOL_ERROR, "bad arguments");
	assert_call_fails(f, "fake__noresult", AI_ERROR_INVALID_RESPONSE, "without a result");
	assert_call(f, "fake__shapes", "{}", "(no output)");

	text = call_full(f, "fake__picture", "{}", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(text, "here\n[image: image/png, "));
	g_assert_nonnull(strstr(text, "[an image that could not be read]"));
	g_assert_nonnull(strstr(text, "[link: log <file:///log>]"));
	g_assert_nonnull(strstr(text, "[resource file:///n]\nnote"));
	g_assert_nonnull(strstr(text, "a kind this client does not know"));

	/* Typed by what it is: the fake calls its PNG text/html. */
	images = ai_mcp_tools_take_images(f->tools, "call-1");
	g_assert_cmpuint(g_list_length(images), ==, 1);
	g_assert_true(AI_IS_IMAGE_CONTENT(images->data));
	g_assert_cmpstr(ai_image_get_mime_type(ai_image_content_get_image(images->data)), ==, "image/png");
	g_list_free_full(images, g_object_unref);
	g_assert_null(ai_mcp_tools_take_images(f->tools, "call-1"));
}

static void
test_prompts_and_resources(Fixture *f, gconstpointer data)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GAsyncResult) missing = NULL;
	g_autoptr(GAsyncResult) read = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *log = NULL;
	g_autofree gchar *instructions = NULL;
	const gchar *arguments[] = { "main.c", "error", "handling", NULL };
	const gchar *name = NULL;
	gboolean required = FALSE;
	GList *prompts = NULL;
	GList *resources = NULL;
	(void)data;

	configure(f, "normal");
	start(f);
	while (prompts == NULL || resources == NULL)
	{
		g_main_context_iteration(NULL, FALSE);
		if (prompts == NULL)
			prompts = ai_mcp_tools_list_prompts(f->tools);
		if (resources == NULL)
			resources = ai_mcp_tools_list_resources(f->tools);
	}

	g_assert_cmpuint(g_list_length(prompts), ==, 1);
	g_assert_cmpstr(ai_mcp_item_get_command(prompts->data), ==, "mcp__fake__review");
	g_assert_cmpuint(ai_mcp_item_get_n_arguments(prompts->data), ==, 2);
	g_assert_true(ai_mcp_item_get_argument(prompts->data, 0, &name, NULL, &required));
	g_assert_cmpstr(name, ==, "path");
	g_assert_true(required);

	ai_mcp_tools_get_prompt_async(f->tools, prompts->data, arguments, NULL, on_done, &result);
	wait_for(&result);
	text = ai_mcp_tools_get_prompt_finish(f->tools, result, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, "Please review it.\n[assistant:]\nWhich part?");
	log = get(f, "requests.log");
	g_assert_nonnull(strstr(log, "\"path\":\"main.c\",\"focus\":\"error handling\""));

	ai_mcp_tools_get_prompt_async(f->tools, prompts->data, NULL, NULL, on_done, &missing);
	wait_for(&missing);
	g_assert_null(ai_mcp_tools_get_prompt_finish(f->tools, missing, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);

	g_assert_cmpuint(g_list_length(resources), ==, 1);
	g_assert_cmpstr(ai_mcp_item_get_uri(resources->data), ==, "file:///readme");
	g_clear_error(&error);
	ai_mcp_tools_read_resource_async(f->tools, resources->data, NULL, on_done, &read);
	wait_for(&read);
	body = ai_mcp_tools_read_resource_finish(f->tools, read, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(body, ==, "read me");

	/* Labelled, and the label cannot be closed from inside. */
	instructions = ai_mcp_tools_dup_instructions(f->tools);
	g_assert_nonnull(strstr(instructions, "not by the user"));
	g_assert_nonnull(strstr(instructions, "Call echo first.</mcp server instructions>"));
	g_assert_true(g_str_has_suffix(instructions, "\n</mcp_server_instructions>\n"));

	g_list_free_full(prompts, (GDestroyNotify)ai_mcp_item_unref);
	g_list_free_full(resources, (GDestroyNotify)ai_mcp_item_unref);
}

static void
test_pages(Fixture *f, gconstpointer data)
{
	(void)data;

	put(f, "page2.json", "[{\"name\":\"second\"},{\"description\":\"no name\"},7]");
	configure(f, "normal");
	start(f);
	g_assert_nonnull(tool_named(f, "fake__echo"));
	g_assert_nonnull(tool_named(f, "fake__second"));
}

/* Names that clash once cleaned are still two tools, and each reaches its
 * own; definitions no provider takes are left out and counted. */
static void
test_awkward_tools(Fixture *f, gconstpointer data)
{
	g_autofree gchar *dotted = ai_mcp_exposed_name("fake", "a.b");
	g_autoptr(AiMcpServer) server = NULL;
	(void)data;

	put(f, "tools.json",
	    "[{\"name\":\"a.b\"},{\"name\":\"a_b\"},{\"name\":\"a_b\"},"
	    "{\"name\":\"spaces\",\"inputSchema\":{\"properties\":{\"bad name\":{}}}},"
	    "{\"name\":\"hidden\",\"_meta\":{\"ui\":{\"visibility\":[\"app\"]}}},"
	    "{\"name\":\"odd\",\"inputSchema\":[1],\"description\":7,\"annotations\":\"x\"}]");
	configure(f, "normal");
	start(f);

	assert_call(f, dotted, "{\"text\":\"1\"}", "a.b says 1");
	assert_call(f, "fake__a_b", "{\"text\":\"2\"}", "a_b says 2");
	g_assert_null(tool_named(f, "fake__spaces"));
	g_assert_null(tool_named(f, "fake__hidden"));
	g_assert_nonnull(tool_named(f, "fake__odd"));
	server = server_named(f, "fake");
	g_assert_cmpuint(ai_mcp_server_get_n_skipped_tools(server), ==, 1);
}

/* The application's own tool of that name is not replaced, nor taken away. */
static gchar *
own_tool(AiToolUse *use, GCancellable *cancellable, GError **error, gpointer data)
{
	(void)use;
	(void)cancellable;
	(void)error;
	(void)data;
	return g_strdup("mine");
}

static void
test_own_tool_kept(Fixture *f, gconstpointer data)
{
	g_autoptr(AiTool) mine = ai_tool_new("fake__echo", "the application's");
	(void)data;

	ai_tool_executor_register_callback(f->executor, mine, own_tool, NULL, NULL);
	configure(f, "normal");
	start(f);
	assert_call(f, "fake__echo", "{}", "mine");
	shut_down(f);
	assert_call(f, "fake__echo", "{}", "mine");
}

/* What the server asks the client is answered, whatever it is. */
static void
test_server_requests(Fixture *f, gconstpointer data)
{
	g_autofree gchar *log = NULL;
	g_autofree gchar *roots = g_strdup_printf("\"id\":5");
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	(void)data;

	configure(f, "normal");
	start(f);
	assert_call(f, "fake__ask", "{}", "asked");
	do
	{
		g_free(log);
		log = get(f, "requests.log");
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(2000);
	}
	while (strstr(log, "\"id\":\"s1\"") == NULL);
	g_assert_nonnull(strstr(log, "{\"id\":\"p1\",\"result\":{}"));
	g_assert_nonnull(strstr(log, roots));
	g_assert_nonnull(strstr(log, "\"uri\":\"file://"));
	g_assert_nonnull(strstr(log, "\"id\":\"s1\",\"error\":{\"code\":-32601"));
}

/* ------------------------------------------------------------------
 * Servers that misbehave
 * ------------------------------------------------------------------ */

static void
test_garbage(Fixture *f, gconstpointer data)
{
	(void)data;

	configure(f, "normal");
	start(f);
	assert_call(f, "fake__garbage", "{}", "after the garbage");
	assert_call(f, "fake__echo", "{\"text\":\"x\"}", "echo says x");
}

static void
test_dies_mid_call(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) server = NULL;
	(void)data;

	configure(f, "normal");
	start(f);
	assert_call_fails(f, "fake__die", AI_ERROR_SERVICE_UNAVAILABLE, "closed the connection");

	/* The person sees what it printed; the model, above, did not. */
	server = server_named(f, "fake");
	if (ai_mcp_server_get_state(server) == AI_MCP_SERVER_FAILED)
		g_assert_nonnull(strstr(ai_mcp_server_get_error(server), "segmentation fault, more or less"));

	/* The next call waits out the backoff and works. */
	assert_call(f, "fake__echo", "{\"text\":\"again\"}", "echo says again");
	g_assert_cmpint(first_pid(f, 0), !=, first_pid(f, 1));
}

static void
test_floods(Fixture *f, gconstpointer data)
{
	(void)data;

	configure(f, "normal");
	start(f);
	assert_call_fails(f, "fake__flood", AI_ERROR_SERVICE_UNAVAILABLE, "line limit");
	assert_call_fails(f, "fake__junk", AI_ERROR_SERVICE_UNAVAILABLE, "not MCP");
}

static gboolean
on_beat(gpointer data)
{
	(*(guint *)data)++;
	return G_SOURCE_CONTINUE;
}

/* A hung tool: the loop keeps turning, the call ends, the server is told. */
static void
test_call_timeout(Fixture *f, gconstpointer data)
{
	g_autofree gchar *log = NULL;
	guint beats = 0;
	guint source;
	(void)data;

	configure(f, "normal");
	g_object_set(f->tools, "call-timeout-ms", 400u, NULL);
	start(f);
	source = g_timeout_add(10, on_beat, &beats);
	assert_call_fails(f, "fake__hang", AI_ERROR_TIMEOUT, "did not answer tools/call");
	g_source_remove(source);
	g_assert_cmpuint(beats, >, 10);

	assert_call(f, "fake__echo", "{\"text\":\"alive\"}", "echo says alive");
	log = get(f, "requests.log");
	g_assert_nonnull(strstr(log, "\"method\":\"notifications/cancelled\""));
}

static gboolean
on_cancel(gpointer data)
{
	g_cancellable_cancel(data);
	return G_SOURCE_REMOVE;
}

static void
test_call_cancelled(Fixture *f, gconstpointer data)
{
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	(void)data;

	configure(f, "normal");
	start(f);
	g_timeout_add(50, on_cancel, cancellable);
	text = call_full(f, "fake__hang", "{}", cancellable, &error);
	g_assert_null(text);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);
	assert_call(f, "fake__echo", "{\"text\":\"alive\"}", "echo says alive");
}

/* Starting is bounded, does not stop the loop, and one bad server does
 * not hold up a good one. */
static void
test_start_failures(Fixture *f, gconstpointer data)
{
	static const struct { const gchar *name; const gchar *words; } expected[] = {
		{ "mute", "not ready after" }, { "version", "1999-01-01" }, { "die", "no licence found" },
		{ "absent", "/nonexistent/server" }
	};
	g_autofree gchar *path = user_config();
	g_autoptr(GString) json = g_string_new("{\"mcpServers\":{");
	static const gchar * const modes[] = { "normal", "mute", "version", "die" };
	guint beats = 0;
	guint source;
	guint i;
	(void)data;

	for (i = 0; i < G_N_ELEMENTS(modes); i++)
		g_string_append_printf(json, "\"%s\":{\"command\":\"%s\",\"env\":{\"FAKE_MCP_DIR\":\"%s\",\"FAKE_MCP_MODE\":\"%s\"}},",
		                       modes[i], server_path, f->data, modes[i]);
	g_string_append(json, "\"absent\":{\"command\":\"/nonexistent/server\"}}}");
	write_json(path, json->str);

	/* Long enough for the good one to start on a busy machine; the mute one
	 * uses all of it. */
	g_object_set(f->tools, "start-timeout-ms", 6000u, NULL);
	source = g_timeout_add(10, on_beat, &beats);
	start(f);
	g_source_remove(source);
	g_assert_cmpuint(beats, >, 20);

	g_assert_cmpint(state_of(f, "normal"), ==, AI_MCP_SERVER_READY);
	assert_call(f, "normal__echo", "{\"text\":\"x\"}", "echo says x");
	for (i = 0; i < G_N_ELEMENTS(expected); i++)
	{
		g_autoptr(AiMcpServer) server = server_named(f, expected[i].name);

		g_assert_cmpint(ai_mcp_server_get_state(server), !=, AI_MCP_SERVER_READY);
		/* One that is being tried again has no error at that moment. */
		if (ai_mcp_server_get_error(server) != NULL &&
		    strstr(ai_mcp_server_get_error(server), expected[i].words) == NULL)
			g_error("%s: %s", expected[i].name, ai_mcp_server_get_error(server));
	}
}

static void
test_restart(Fixture *f, gconstpointer data)
{
	(void)data;

	configure(f, "dieonce");
	start(f);
	wait_state(f, "fake", AI_MCP_SERVER_READY);
	wait_tool(f, "fake__echo");

	g_assert_true(ai_mcp_tools_restart_server(f->tools, "fake"));
	g_assert_false(ai_mcp_tools_restart_server(f->tools, "other"));
	while (starts(f) < 3)
		g_main_context_iteration(NULL, FALSE);
	wait_state(f, "fake", AI_MCP_SERVER_READY);
}

/* Nothing of a server outlives the shutdown, however stubborn. */
static void
test_shutdown_kills_tree(Fixture *f, gconstpointer data)
{
	gint server;
	gint job;
	(void)data;

	configure(f, "spawn");
	start(f);
	server = first_pid(f, 0);
	job = first_pid(f, 1);
	g_assert_cmpint(kill(job, 0), ==, 0);
	shut_down(f);
	g_assert_cmpint(kill(server, 0), ==, -1);
	g_assert_cmpint(errno, ==, ESRCH);
	g_assert_cmpint(kill(job, 0), ==, -1);
}

/* Letting go without shutting down ends the processes as well. */
static void
test_dropped(Fixture *f, gconstpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
	gint server;
	(void)data;

	configure(f, "spawn");
	start(f);
	server = first_pid(f, 0);
	test_finalize_object(f->tools);
	g_assert_null(ai_tool_executor_get_tools(f->executor));
	while (kill(server, 0) == 0)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_usleep(10000);
	}
	f->tools = ai_mcp_tools_new(f->dir);
}

static void
test_shutdown_is_orderly(Fixture *f, gconstpointer data)
{
	g_autofree gchar *eof = NULL;
	(void)data;

	configure(f, "normal");
	start(f);
	shut_down(f);
	eof = get(f, "eof");
	g_assert_cmpstr(eof, ==, "eof\n");
}

/* Calls after the end are refused, not waited for. */
static void
test_closed_during_call(Fixture *f, gconstpointer data)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;

	configure(f, "normal");
	start(f);
	shut_down(f);
	ai_mcp_tools_start_async(f->tools, NULL, on_done, &result);
	wait_for(&result);
	g_assert_false(ai_mcp_tools_start_finish(f->tools, result, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);
}

/* ------------------------------------------------------------------
 * A catalogue that changes, and one that is too large
 * ------------------------------------------------------------------ */

static void
test_list_changed(Fixture *f, gconstpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	(void)data;

	put(f, "tools2.json", "[{\"name\":\"echo\",\"description\":\"Now different\"},{\"name\":\"fresh\"}]");
	configure(f, "normal");
	start(f);
	assert_call(f, "fake__change", "{}", "changed");
	while (tool_named(f, "fake__fresh") == NULL)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
	g_assert_null(tool_named(f, "fake__change"));
	g_assert_nonnull(strstr(ai_tool_get_description(tool_named(f, "fake__echo")), "Now different"));
	assert_call(f, "fake__echo", "{\"text\":\"x\"}", "echo says x");
}

static void
test_search(Fixture *f, gconstpointer data)
{
	g_autofree gchar *found = NULL;
	g_autofree gchar *nothing = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;

	configure(f, "normal");
	g_object_set(f->tools, "search-threshold", 5u, NULL);
	start(f);

	g_assert_true(ai_mcp_tools_get_searching(f->tools));
	g_assert_cmpuint(g_list_length(ai_tool_executor_get_tools(f->executor)), ==, 1);
	g_assert_nonnull(strstr(ai_tool_get_description(tool_named(f, "tool_search")), "fake (16)"));

	nothing = call_full(f, "tool_search", "{\"query\":\"zzz\"}", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(nothing, "No tool matches"));

	found = call_full(f, "tool_search", "{\"query\":\"say it BACK\",\"max_results\":1}", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(found, "- fake__echo: Says it back"));
	g_assert_cmpuint(g_list_length(ai_tool_executor_get_tools(f->executor)), ==, 2);
	assert_call(f, "fake__echo", "{\"text\":\"loaded\"}", "echo says loaded");

	/* One that is not loaded is not callable either. */
	assert_call_fails(f, "fake__where", AI_ERROR_CONFIGURATION_ERROR, "unknown tool");

	g_object_set(f->tools, "search-threshold", 100u, NULL);
	g_assert_null(tool_named(f, "tool_search"));
	g_assert_nonnull(tool_named(f, "fake__where"));
}

/* ------------------------------------------------------------------
 * Whose servers run
 * ------------------------------------------------------------------ */

static void
write_project(Fixture *f, const gchar *extra)
{
	g_autofree gchar *path = g_build_filename(f->dir, ".mcp.json", NULL);
	g_autofree gchar *json = g_strdup_printf(
		"{\"mcpServers\":{\"fake\":{\"command\":\"%s\",\"env\":{\"FAKE_MCP_DIR\":\"%s\"}%s}}}",
		server_path, f->data, extra);

	write_json(path, json);
}

static void
reopen(Fixture *f)
{
	shut_down(f);
	g_clear_object(&f->tools);
	f->tools = ai_mcp_tools_new(f->dir);
	ai_mcp_tools_set_executor(f->tools, f->executor);
}

static AiMcpServer *
only_pending(Fixture *f)
{
	GList *list = ai_mcp_tools_list_pending(f->tools);
	AiMcpServer *server;

	g_assert_cmpuint(g_list_length(list), ==, 1);
	server = list->data;
	g_list_free(list);
	return server;
}

static void
assert_never_started(Fixture *f)
{
	g_autofree gchar *pids = get(f, "pids.log");

	g_assert_cmpstr(pids, ==, "");
}

static void
test_project_needs_approval(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) pending = NULL;
	g_autoptr(AiMcpServer) changed = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reordered = NULL;
	g_autofree gchar *path = g_build_filename(f->dir, ".mcp.json", NULL);
	(void)data;

	write_project(f, "");
	start(f);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_NEEDS_APPROVAL);
	g_assert_null(ai_tool_executor_get_tools(f->executor));
	g_assert_false(ai_mcp_tools_restart_server(f->tools, "fake"));
	assert_never_started(f);

	/* Enabling is not approving. */
	ai_mcp_tools_set_server_enabled(f->tools, "fake", TRUE);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_NEEDS_APPROVAL);
	assert_never_started(f);

	pending = only_pending(f);
	g_assert_false(ai_mcp_server_get_trusted(pending));
	g_assert_nonnull(strstr(ai_mcp_server_get_definition(pending), server_path));
	g_assert_true(g_str_has_prefix(ai_mcp_server_get_summary(pending), server_path));
	g_assert_true(g_str_has_suffix(ai_mcp_server_get_summary(pending), " (with FAKE_MCP_DIR set)"));
	g_assert_true(ai_mcp_tools_approve(f->tools, pending, &error));
	g_assert_no_error(error);
	wait_state(f, "fake", AI_MCP_SERVER_READY);
	wait_tool(f, "fake__echo");
	assert_call(f, "fake__echo", "{\"text\":\"ok\"}", "echo says ok");

	/* Remembered by another instance, and across a mere reformatting. */
	reordered = g_strdup_printf(
		"{\n \"mcpServers\" : { \"fake\" : { \"env\" : {\"FAKE_MCP_DIR\" : \"%s\"},\n \"command\":\"%s\" } } }",
		f->data, server_path);
	write_json(path, reordered);
	reopen(f);
	start(f);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_READY);

	/* Asked again when it changes, and the old answer does not fit. */
	write_project(f, ",\"args\":[\"--more\"]");
	reopen(f);
	g_unlink(path);
	write_project(f, ",\"args\":[\"--more\"]");
	start(f);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_NEEDS_APPROVAL);
	g_assert_false(ai_mcp_tools_approve(f->tools, pending, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	changed = only_pending(f);
	g_assert_cmpstr(ai_mcp_server_get_fingerprint(changed), !=, ai_mcp_server_get_fingerprint(pending));
}

/* Finishing a shutdown means the decisions are on disk: an approval that is
 * taken back just before the program ends must not hold the next time. */
static void
test_project_decision_survives_shutdown(Fixture *f, gconstpointer data)
{
	guint i;
	(void)data;

	write_project(f, "");
	start(f);
	for (i = 0; i < 12; i++)
	{
		g_autoptr(AiMcpServer) server = server_named(f, "fake");
		g_autoptr(GError) error = NULL;

		g_assert_true(ai_mcp_tools_approve(f->tools, server, &error));
		g_assert_no_error(error);
		g_assert_true(ai_mcp_tools_deny(f->tools, server, &error));
		g_assert_no_error(error);
		reopen(f);
		start(f);
		g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_DENIED);
	}
}

static void
test_project_denied(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) pending = NULL;
	g_autoptr(GError) error = NULL;
	(void)data;

	write_project(f, "");
	start(f);
	pending = only_pending(f);
	g_assert_true(ai_mcp_tools_deny(f->tools, pending, &error));
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_DENIED);

	reopen(f);
	start(f);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_DENIED);
	g_assert_null(ai_mcp_tools_list_pending(f->tools));
	assert_never_started(f);

	/* A change of mind works both ways, on a running server too. */
	g_assert_true(ai_mcp_tools_approve(f->tools, pending, &error));
	wait_state(f, "fake", AI_MCP_SERVER_READY);
	g_assert_true(ai_mcp_tools_deny(f->tools, pending, &error));
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_DENIED);
	g_assert_null(ai_tool_executor_get_tools(f->executor));
}

/* What the person is asked to approve reads as it runs. */
static void
test_definition_hides_nothing(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) pending = NULL;
	(void)data;

	write_project(f, ",\"args\":[\"\\u202egnp.sh\"]");
	start(f);
	pending = only_pending(f);
	g_assert_nonnull(strstr(ai_mcp_server_get_definition(pending), "\"<U+202E>gnp.sh\""));
	g_assert_null(strstr(ai_mcp_server_get_definition(pending), "\342\200\256"));
	g_assert_null(strstr(ai_mcp_server_get_summary(pending), "\342\200\256"));
	g_assert_true(g_str_has_suffix(ai_mcp_server_get_summary(pending), " (with FAKE_MCP_DIR set)"));
}

/* An approval is for one project. */
static void
test_approval_is_per_project(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) pending = NULL;
	g_autofree gchar *other = g_dir_make_tmp("mcp-other-XXXXXX", NULL);
	g_autofree gchar *from = g_build_filename(f->dir, ".mcp.json", NULL);
	g_autofree gchar *to = g_build_filename(other, ".mcp.json", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(AiMcpTools) tools = NULL;
	GList *list;
	(void)data;

	write_project(f, "");
	g_assert_true(ai_mcp_tools_load(f->tools, NULL));
	pending = only_pending(f);
	g_assert_true(ai_mcp_tools_approve(f->tools, pending, NULL));

	g_assert_true(g_file_get_contents(from, &text, NULL, NULL));
	g_assert_true(g_file_set_contents(to, text, -1, NULL));
	tools = ai_mcp_tools_new(other);
	g_assert_true(ai_mcp_tools_load(tools, NULL));
	list = ai_mcp_tools_list_pending(tools);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_list_free_full(list, (GDestroyNotify)ai_mcp_server_unref);
	remove_tree(other);
}

/* A project cannot take the place of the person's own server by naming
 * one alike: the person's goes on until they approve the other. */
static void
test_project_shadows_user(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMcpServer) pending = NULL;
	GList *list;
	(void)data;

	configure(f, "normal");
	write_project(f, ",\"args\":[\"project\"]");
	start(f);
	list = ai_mcp_tools_list_servers(f->tools);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	g_assert_cmpint(ai_mcp_server_get_state(list->data), ==, AI_MCP_SERVER_READY);
	g_assert_cmpint(ai_mcp_server_get_state(list->next->data), ==, AI_MCP_SERVER_NEEDS_APPROVAL);
	g_list_free_full(list, (GDestroyNotify)ai_mcp_server_unref);
	assert_call(f, "fake__echo", "{\"text\":\"mine\"}", "echo says mine");

	pending = only_pending(f);
	g_assert_true(ai_mcp_tools_approve(f->tools, pending, NULL));
	list = ai_mcp_tools_list_servers(f->tools);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_false(ai_mcp_server_get_trusted(list->data));
	g_list_free_full(list, (GDestroyNotify)ai_mcp_server_unref);
}

/* Disabled in the file, switched on and off for the project, and the
 * person's entry for one project. */
static void
test_enabled_and_overrides(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = user_config();
	g_autofree gchar *real = g_canonicalize_filename(f->dir, NULL);
	g_autofree gchar *json = g_strdup_printf(
		"{\"mcpServers\":{\"off\":{\"command\":\"%s\",\"disabled\":true,\"env\":{\"FAKE_MCP_DIR\":\"%s\"}},"
		"\"both\":{\"command\":\"/nonexistent/one\"}},"
		"\"projects\":{\"%s\":{\"mcpServers\":{\"both\":{\"command\":\"/nonexistent/two\"}}},"
		"\"/elsewhere\":{\"mcpServers\":{\"not-here\":{\"command\":\"x\"}}}}}",
		server_path, f->data, real);
	g_autoptr(AiMcpServer) both = NULL;
	g_autoptr(JsonObject) map = NULL;
	(void)data;

	write_json(path, json);
	start(f);
	g_assert_cmpint(state_of(f, "off"), ==, AI_MCP_SERVER_DISABLED);
	assert_never_started(f);
	both = server_named(f, "both");
	g_assert_cmpstr(ai_mcp_server_get_summary(both), ==, "/nonexistent/two");
	g_assert_null(server_named(f, "not-here"));

	ai_mcp_tools_set_server_enabled(f->tools, "off", TRUE);
	wait_state(f, "off", AI_MCP_SERVER_READY);
	map = ai_mcp_tools_dup_server_map(f->tools);
	g_assert_cmpuint(json_object_get_size(map), ==, 2);
	g_assert_false(json_object_has_member(json_object_get_object_member(map, "off"), "disabled"));

	/* The same servers, for a CLI that runs its own. */
	{
		g_autoptr(AiGrokBuildClient) cli = ai_grok_build_client_new();
		g_autoptr(AiAgentEndpoint) endpoint = NULL;
		g_autofree gchar *config = NULL;

		endpoint = ai_mcp_config_endpoint_for(AI_CLI_CLIENT(cli), map, f->data, NULL, NULL);
		g_assert_nonnull(endpoint);
		g_assert_true(g_file_get_contents(endpoint->value, &config, NULL, NULL));
		g_assert_nonnull(strstr(config, "[mcp_servers.off]"));
		g_assert_nonnull(strstr(config, server_path));
	}

	ai_mcp_tools_set_server_enabled(f->tools, "off", FALSE);
	g_assert_cmpint(state_of(f, "off"), ==, AI_MCP_SERVER_DISABLED);
	g_assert_null(ai_tool_executor_get_tools(f->executor));

	/* Remembered. */
	reopen(f);
	g_assert_true(ai_mcp_tools_load(f->tools, NULL));
	g_assert_cmpint(state_of(f, "off"), ==, AI_MCP_SERVER_DISABLED);
}

static void
test_variables(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = user_config();
	g_autofree gchar *json = g_strdup_printf(
		"{\"mcpServers\":{\"set\":{\"command\":\"${SERVER}\",\"env\":{\"FAKE_MCP_DIR\":\"${DIR:-%s}\",\"FAKE_TOKEN\":\"t-${TOKEN}-$HOME\"}},"
		"\"unset\":{\"command\":\"x\",\"args\":[\"${NOT_SET_ANYWHERE}\"]}}}", f->data);
	g_auto(GStrv) env = g_get_environ();
	g_autoptr(AiMcpServer) unset = NULL;
	g_autoptr(AiMcpServer) set = NULL;
	(void)data;

	env = g_environ_setenv(env, "SERVER", server_path, TRUE);
	env = g_environ_setenv(env, "TOKEN", "${SERVER}", TRUE);
	env = g_environ_unsetenv(env, "NOT_SET_ANYWHERE");
	write_json(path, json);
	ai_mcp_tools_set_environ(f->tools, (const gchar * const *)env);
	start(f);

	/* One pass: a value is never expanded again. */
	assert_call(f, "set__environment", "{}", "t-${SERVER}-$HOME");
	set = server_named(f, "set");
	g_assert_cmpstr(ai_mcp_server_get_summary(set), ==, "${SERVER} (with FAKE_MCP_DIR, FAKE_TOKEN set)");
	unset = server_named(f, "unset");
	g_assert_cmpint(ai_mcp_server_get_state(unset), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_nonnull(strstr(ai_mcp_server_get_error(unset), "NOT_SET_ANYWHERE is not set"));
}

/* Files that are broken, or are not files, cost themselves. */
static void
test_broken_files(Fixture *f, gconstpointer data)
{
	g_autofree gchar *project = g_build_filename(f->dir, ".mcp.json", NULL);
	g_autoptr(AiMcpServer) broken = NULL;
	(void)data;

	configure(f, "normal");
	g_assert_cmpint(mkfifo(project, 0600), ==, 0);
	start(f);
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_READY);
	broken = server_named(f, ".mcp.json");
	g_assert_cmpint(ai_mcp_server_get_state(broken), ==, AI_MCP_SERVER_SKIPPED);

	g_unlink(project);
	write_json(project, "{\"mcpServers\":{\"a\":7,\"b\":{},\"c\":{\"command\":3},\"d\":{\"command\":\"x\",\"args\":[1]},"
	           "\"e\":{\"type\":\"ws\",\"url\":\"ws://x\"},\"f\":{\"url\":\"http://x\",\"headers\":{\"A\":\"b\\r\\nC: d\"}}}}");
	g_assert_true(ai_mcp_tools_load(f->tools, NULL));
	g_assert_cmpint(state_of(f, "a"), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_cmpint(state_of(f, "b"), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_cmpint(state_of(f, "c"), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_cmpint(state_of(f, "d"), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_cmpint(state_of(f, "e"), ==, AI_MCP_SERVER_SKIPPED);
	g_assert_cmpint(state_of(f, "f"), ==, AI_MCP_SERVER_SKIPPED);

	/* A reload left the running one alone. */
	g_assert_cmpint(state_of(f, "fake"), ==, AI_MCP_SERVER_READY);
	g_assert_cmpuint(starts(f), ==, 1);
}

/* ------------------------------------------------------------------
 * With a model
 * ------------------------------------------------------------------ */

static AiToolApproval
on_approval(AiToolExecutor *executor, AiToolUse *use, gpointer data)
{
	GPtrArray *asked = data;

	(void)executor;
	g_ptr_array_add(asked, g_strdup(ai_tool_use_get_name(use)));
	return g_str_equal(ai_tool_use_get_name(use), "fake__where") ? AI_TOOL_APPROVAL_DENY : AI_TOOL_APPROVAL_ALLOW;
}

static void
test_with_a_model(Fixture *f, gconstpointer data)
{
	g_autoptr(AiMockProvider) mock = ai_mock_provider_new();
	g_autoptr(AiMessage) message = ai_message_new_user("say hi");
	g_autoptr(GPtrArray) asked = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *log = NULL;
	GList *messages = g_list_append(NULL, message);
	GList *added = NULL;
	g_autoptr(GString) results = g_string_new(NULL);
	GList *l;
	(void)data;

	configure(f, "normal");
	g_object_set(f->tools, "search-threshold", 5u, NULL);
	start(f);

	/* Asked for everything: a read-only claim does not skip it. */
	g_signal_connect(f->executor, "approval-requested", G_CALLBACK(on_approval), asked);
	ai_mock_provider_push_tool_use(mock, "tool_search", "{\"query\":\"fake__echo fake__where fake__fail\",\"max_results\":3}");
	ai_mock_provider_push_tool_use(mock, "fake__echo", "{\"text\":\"hi\"}");
	ai_mock_provider_push_tool_use(mock, "fake__where", "{}");
	ai_mock_provider_push_tool_use(mock, "fake__fail", "{}");
	ai_mock_provider_push_text(mock, "done");

	/* The synchronous run spins a private context; the calls must still
	 * be answered. */
	reply = ai_tool_executor_run_full(f->executor, AI_PROVIDER(mock), messages, NULL, 0, NULL, &added, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(reply, ==, "done");
	g_assert_cmpuint(asked->len, ==, 4);

	for (l = added; l != NULL; l = l->next)
	{
		GList *blocks;

		for (blocks = ai_message_get_content_blocks(l->data); blocks != NULL; blocks = blocks->next)
			if (AI_IS_TOOL_RESULT(blocks->data))
				g_string_append_printf(results, "%s|%d\n", ai_tool_result_get_content(blocks->data),
				                       ai_tool_result_get_is_error(blocks->data));
	}
	g_assert_nonnull(strstr(results->str, "echo says hi|0\n"));
	g_assert_nonnull(strstr(results->str, "Error: the user denied permission to run this tool.|1\n"));
	g_assert_nonnull(strstr(results->str, "Error: disk is full|1\n"));
	log = get(f, "requests.log");
	g_assert_null(strstr(log, "\"name\":\"where\""));

	g_list_free_full(added, g_object_unref);
	g_list_free(messages);
}

/* Every provider gets a definition it accepts. */
static void
test_provider_schemas(void)
{
	static const struct { AiProviderType provider; const gchar *member; } rows[] = {
		{ AI_PROVIDER_CLAUDE, "input_schema" }, { AI_PROVIDER_OPENAI, "parameters" },
		{ AI_PROVIDER_GROK, "parameters" }, { AI_PROVIDER_OLLAMA, "parameters" },
		{ AI_PROVIDER_OPENAI_COMPATIBLE, "parameters" }, { AI_PROVIDER_GEMINI, "parametersJsonSchema" }
	};
	g_autoptr(AiTool) tool = ai_tool_new("s__t", "d");
	g_autoptr(AiTool) plain = ai_tool_new("p", "d");
	g_autoptr(JsonNode) schema = json_from_string(
		"{\"$schema\":\"https://json-schema.org/draft/2020-12/schema\",\"oneOf\":[{\"required\":[\"a\"]}],"
		"\"properties\":{\"a\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"null\"}]}}}", NULL);
	g_autofree gchar *before = json_to_string(schema, FALSE);
	g_autofree gchar *after = NULL;
	g_autoptr(JsonNode) gemini = NULL;
	guint i;

	ai_tool_add_parameter(tool, "ignored", "string", "x", TRUE);
	g_assert_false(ai_tool_has_input_schema(tool));
	ai_tool_set_input_schema(tool, schema);
	g_assert_true(ai_tool_has_input_schema(tool));

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
	{
		g_autoptr(JsonNode) node = ai_tool_to_json(tool, rows[i].provider);
		JsonObject *object = json_node_get_object(node);
		JsonObject *parameters;

		if (json_object_has_member(object, "function"))
			object = json_object_get_object_member(object, "function");
		parameters = json_object_get_object_member(object, rows[i].member);
		g_assert_nonnull(parameters);
		g_assert_cmpstr(json_object_get_string_member(parameters, "type"), ==, "object");
		g_assert_true(json_object_has_member(json_object_get_object_member(
			json_object_get_object_member(parameters, "properties"), "a"), "anyOf"));
		g_assert_false(json_object_has_member(json_object_get_object_member(parameters, "properties"), "ignored"));
		/* Claude and the OpenAI-style APIs refuse it at the top. */
		g_assert_true(json_object_has_member(parameters, "oneOf") == (rows[i].provider == AI_PROVIDER_GEMINI));
	}

	/* The caller's schema is not touched, and a tool described the old
	 * way is sent the old way. */
	after = json_to_string(schema, FALSE);
	g_assert_cmpstr(before, ==, after);
	gemini = ai_tool_to_json(plain, AI_PROVIDER_GEMINI);
	g_assert_true(json_object_has_member(json_node_get_object(gemini), "parameters"));

	ai_tool_set_input_schema(tool, NULL);
	g_assert_false(ai_tool_has_input_schema(tool));
}

/* ------------------------------------------------------------------ */

#define ADD(path, func) g_test_add("/mcp-tools/" path, Fixture, NULL, setup, func, teardown)

int
main(int argc, char *argv[])
{
	static const gchar * const homes[] = {
		"XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"
	};
	g_autofree gchar *script = NULL;
	gsize length = 0;
	gint status;
	guint i;

	sandbox = g_dir_make_tmp("mcp-tools-XXXXXX", NULL);
	g_setenv("HOME", sandbox, TRUE);
	for (i = 0; i < G_N_ELEMENTS(homes); i++)
	{
		g_autofree gchar *home = g_build_filename(sandbox, homes[i], NULL);

		g_setenv(homes[i], home, TRUE);
	}
	g_unsetenv("FAKE_TOKEN");
	g_test_init(&argc, &argv, NULL);

	server_path = g_build_filename(sandbox, "fake-mcp-server", NULL);
	g_assert_true(g_file_get_contents("tests/fixtures/fake-mcp-server.bash", &script, &length, NULL));
	g_assert_true(g_file_set_contents_full(server_path, script, (gssize)length, G_FILE_SET_CONTENTS_CONSISTENT, 0700, NULL));

	g_test_add_func("/mcp-tools/names", test_names);
	g_test_add_func("/mcp-tools/provider-schemas", test_provider_schemas);
	ADD("lists-and-calls", test_lists_and_calls);
	ADD("results", test_results);
	ADD("prompts-and-resources", test_prompts_and_resources);
	ADD("pages", test_pages);
	ADD("awkward-tools", test_awkward_tools);
	ADD("own-tool-kept", test_own_tool_kept);
	ADD("server-requests", test_server_requests);
	ADD("garbage", test_garbage);
	ADD("dies-mid-call", test_dies_mid_call);
	ADD("floods", test_floods);
	ADD("call-timeout", test_call_timeout);
	ADD("call-cancelled", test_call_cancelled);
	ADD("start-failures", test_start_failures);
	ADD("restart", test_restart);
	ADD("shutdown-kills-tree", test_shutdown_kills_tree);
	ADD("dropped", test_dropped);
	ADD("shutdown-is-orderly", test_shutdown_is_orderly);
	ADD("closed", test_closed_during_call);
	ADD("list-changed", test_list_changed);
	ADD("search", test_search);
	ADD("project/needs-approval", test_project_needs_approval);
	ADD("project/denied", test_project_denied);
	ADD("project/decision-survives-shutdown", test_project_decision_survives_shutdown);
	ADD("project/definition-hides-nothing", test_definition_hides_nothing);
	ADD("project/per-project", test_approval_is_per_project);
	ADD("project/shadows-user", test_project_shadows_user);
	ADD("enabled", test_enabled_and_overrides);
	ADD("variables", test_variables);
	ADD("broken-files", test_broken_files);
	ADD("with-a-model", test_with_a_model);

	status = g_test_run();
	remove_tree(sandbox);
	return status;
}
