/*
 * test-mcp-app.c - MCP Apps, and pages an agent made
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <string.h>
#include <glib.h>
#include <glib/gstdio.h>

#include "ai-glib.h"

static gchar *sandbox;
static gchar *data_dir;

static const gchar *TOOLS =
	"[{\"name\":\"echo\",\"description\":\"d\",\"_meta\":{\"ui\":{\"resourceUri\":\"ui://fake/view\"}}},"
	"{\"name\":\"a_b\",\"_meta\":{\"ui\":{\"visibility\":[\"model\"]}}},"
	"{\"name\":\"structured\",\"_meta\":{\"ui\":{\"visibility\":[\"app\"]}}}]";

static gchar *
in(const gchar *dir, const gchar *name)
{
	return g_build_filename(dir, name, NULL);
}

static void
put(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = in(dir, name);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
	(void)source;
	*(GAsyncResult **)data = g_object_ref(result);
}

static void
on_app(AiMcpTools *tools, AiMcpApp *app, gpointer data)
{
	(void)tools;
	g_assert_null(*(AiMcpApp **)data);
	*(AiMcpApp **)data = g_object_ref(app);
}

static void
on_sent(AiMcpApp *app, const gchar *json, gpointer data)
{
	(void)app;
	g_ptr_array_add(data, g_strdup(json));
}

static gboolean
on_allow(AiMcpApp *app, const gchar *method, const gchar *detail, gpointer data)
{
	GString *asked = data;

	(void)app;
	g_string_append_printf(asked, "%s %s\n", method, detail);
	return strstr(detail, "no-thanks") == NULL;
}

static void
on_text(AiMcpApp *app, const gchar *text, gpointer data)
{
	(void)app;
	g_string_append_printf(data, "-> %s\n", text);
}

static void
on_size(AiMcpApp *app, gint width, gint height, gpointer data)
{
	(void)app;
	g_string_append_printf(data, "%dx%d\n", width, height);
}

/* What the app answers to @json. */
static const gchar *
tell(AiMcpApp *app, GPtrArray *sent, const gchar *json)
{
	guint before = sent->len;
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	ai_mcp_app_receive(app, json);
	while (sent->len == before)
	{
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
	}
	return g_ptr_array_index(sent, sent->len - 1);
}

static void
assert_says(const gchar *text, const gchar *words)
{
	if (strstr(text, words) == NULL)
		g_error("'%s' is not in: %s", words, text);
}

static void
test_app(void)
{
	g_autoptr(AiMcpTools) tools = ai_mcp_tools_new(NULL);
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty();
	g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string("c9", "fake__echo", "{\"text\":\"island\"}");
	g_autoptr(GAsyncResult) started = NULL;
	g_autoptr(GAsyncResult) stopped = NULL;
	g_autoptr(AiMcpApp) app = NULL;
	g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GString) asked = g_string_new(NULL);
	g_autoptr(GString) heard = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *log_path = in(data_dir, "requests.log");
	g_autofree gchar *log = NULL;
	guint count;

	g_object_set(tools, "enable-apps", TRUE, NULL);
	ai_mcp_tools_set_executor(tools, executor);
	g_signal_connect(tools, "app-ready", G_CALLBACK(on_app), &app);
	ai_mcp_tools_start_async(tools, NULL, on_done, &started);
	while (started == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(ai_mcp_tools_start_finish(tools, started, NULL));
	g_assert_true(g_file_get_contents(log_path, &log, NULL, NULL));
	assert_says(log, "\"io.modelcontextprotocol/ui\":{\"mimeTypes\":[\"text/html;profile=mcp-app\"]}");

	text = ai_tool_executor_execute(executor, use, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, "echo says island");
	while (app == NULL)
		g_main_context_iteration(NULL, TRUE);

	g_assert_cmpstr(ai_mcp_app_get_server(app), ==, "fake");
	g_assert_cmpstr(ai_mcp_app_get_tool(app), ==, "echo");
	g_assert_cmpstr(ai_mcp_app_get_tool_use_id(app), ==, "c9");
	g_assert_cmpstr(ai_mcp_app_get_uri(app), ==, "ui://fake/view");
	g_assert_cmpstr(ai_mcp_app_get_html(app), ==, "<p>hi</p>");
	g_assert_cmpstr(ai_mcp_app_get_input_json(app), ==, "{\"text\":\"island\"}");
	g_assert_cmpint(ai_mcp_app_get_permissions(app), ==, AI_MCP_APP_PERMISSION_CAMERA);
	g_assert_true(ai_mcp_app_get_prefers_border(app));

	/* One origin of three is an origin; the others would have written
	 * the policy themselves. */
	assert_says(ai_mcp_app_get_csp(app), "connect-src https://api.example;");
	assert_says(ai_mcp_app_get_csp(app), "script-src 'self' 'unsafe-inline' https://*.cdn.example;");
	assert_says(ai_mcp_app_get_csp(app), "default-src 'none'");
	g_assert_null(strstr(ai_mcp_app_get_csp(app), "x.example"));
	g_assert_null(strstr(ai_mcp_app_get_csp(app), " *;"));

	g_signal_connect(app, "send-message", G_CALLBACK(on_sent), sent);

	/* Nothing is pushed at a page that has not said hello. */
	ai_mcp_app_set_host_context(app, "{\"theme\":\"dark\"}");
	g_assert_cmpuint(sent->len, ==, 0);
	tell(app, sent, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ui/initialize\",\"params\":{}}");
	assert_says(g_ptr_array_index(sent, 0), "\"protocolVersion\":\"2026-01-26\"");
	assert_says(g_ptr_array_index(sent, 0), "\"theme\":\"dark\"");
	assert_says(g_ptr_array_index(sent, 0), "\"name\":\"echo\"");
	ai_mcp_app_receive(app, "{\"jsonrpc\":\"2.0\",\"method\":\"ui/notifications/initialized\"}");
	g_assert_cmpuint(sent->len, ==, 3);
	assert_says(g_ptr_array_index(sent, 1), "ui/notifications/tool-input\",\"params\":{\"arguments\":{\"text\":\"island\"}}");
	assert_says(g_ptr_array_index(sent, 2), "ui/notifications/tool-result\",\"params\":{\"content\":[");
	ai_mcp_app_set_host_context(app, "{\"theme\":\"light\"}");
	assert_says(g_ptr_array_index(sent, 3), "ui/notifications/host-context-changed");

	/* With nobody to ask, the answer is no. */
	assert_says(tell(app, sent, "{\"id\":\"q\",\"method\":\"tools/call\",\"params\":{\"name\":\"echo\"}}"),
	            "\"id\":\"q\",\"error\":{\"code\":-32000");
	g_signal_connect(app, "allow-request", G_CALLBACK(on_allow), asked);
	g_signal_connect(app, "open-link", G_CALLBACK(on_text), heard);
	g_signal_connect(app, "user-message", G_CALLBACK(on_text), heard);
	g_signal_connect(app, "model-context", G_CALLBACK(on_text), heard);
	g_signal_connect(app, "size-changed", G_CALLBACK(on_size), heard);

	assert_says(tell(app, sent, "{\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"structured\",\"arguments\":{}}}"),
	            "\"id\":2,\"result\":{\"content\":[],\"structuredContent\":{\"total\":7}}");
	/* Not for apps, and not there at all. */
	assert_says(tell(app, sent, "{\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"a_b\"}}"), "-32602");
	assert_says(tell(app, sent, "{\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"bash\"}}"), "-32602");
	assert_says(tell(app, sent, "{\"id\":4,\"method\":\"resources/read\",\"params\":{\"uri\":\"file:///readme\"}}"), "read me");

	assert_says(tell(app, sent, "{\"id\":5,\"method\":\"ui/open-link\",\"params\":{\"url\":\"file:///etc/passwd\"}}"), "-32000");
	assert_says(tell(app, sent, "{\"id\":5,\"method\":\"ui/open-link\",\"params\":{\"url\":\"https://no-thanks.example\"}}"), "-32000");
	assert_says(tell(app, sent, "{\"id\":5,\"method\":\"ui/open-link\",\"params\":{\"url\":\"https://ok.example/\"}}"), "\"result\":{}");
	assert_says(tell(app, sent, "{\"id\":6,\"method\":\"ui/message\",\"params\":{\"role\":\"user\",\"content\":{\"type\":\"text\",\"text\":\"more\"}}}"), "\"result\":{}");
	assert_says(tell(app, sent, "{\"id\":7,\"method\":\"ui/update-model-context\",\"params\":{\"structuredContent\":{\"zoom\":3}}}"), "\"result\":{}");
	assert_says(tell(app, sent, "{\"id\":8,\"method\":\"sampling/createMessage\"}"), "-32601");
	assert_says(tell(app, sent, "{\"id\":9,\"method\":\"ping\"}"), "\"id\":9,\"result\":{}");
	assert_says(tell(app, sent, "{\"id\":10,\"method\":\"ui/request-display-mode\",\"params\":{\"mode\":\"fullscreen\"}}"), "\"mode\":\"inline\"");
	ai_mcp_app_receive(app, "{\"method\":\"ui/notifications/size-changed\",\"params\":{\"width\":1e300,\"height\":40}}");
	g_assert_cmpstr(heard->str, ==, "-> https://ok.example/\n-> more\n-> {\"zoom\":3}\n16384x40\n");
	g_assert_null(strstr(asked->str, "passwd"));

	/* Malformed: ignored, and nothing is logged as a fault of ours. */
	count = sent->len;
	ai_mcp_app_receive(app, "not json");
	ai_mcp_app_receive(app, "[1]");
	ai_mcp_app_receive(app, "{\"id\":{},\"method\":\"ping\"}");
	ai_mcp_app_receive(app, "{\"id\":1,\"method\":7,\"params\":[]}");
	g_assert_cmpuint(sent->len, ==, count);

	ai_mcp_app_close(app, "the window closed");
	assert_says(g_ptr_array_index(sent, sent->len - 1), "ui/resource-teardown\",\"params\":{\"reason\":\"the window closed\"}");
	count = sent->len;
	ai_mcp_app_receive(app, "{\"id\":11,\"method\":\"ping\"}");
	g_assert_cmpuint(sent->len, ==, count);

	ai_mcp_tools_shutdown_async(tools, NULL, on_done, &stopped);
	while (stopped == NULL)
		g_main_context_iteration(NULL, TRUE);
}

/* ------------------------------------------------------------------
 * render_html
 * ------------------------------------------------------------------ */

static void
on_render(AiHtmlRender *render, const gchar *id, gpointer data)
{
	g_assert_cmpstr(id, ==, "h1");
	*(AiHtmlRender **)data = ai_html_render_ref(render);
}

static void
on_freed(gpointer data)
{
	(*(guint *)data)++;
}

static gchar *
render(AiToolExecutor *executor, const gchar *html, const gchar *text, GError **error)
{
	g_autoptr(JsonObject) input = json_object_new();
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	g_autofree gchar *json = NULL;
	g_autoptr(AiToolUse) use = NULL;

	json_object_set_string_member(input, "title", "A\nchart");
	if (html != NULL)
		json_object_set_string_member(input, "html", html);
	if (text != NULL)
		json_object_set_string_member(input, "text_alternative", text);
	json_node_set_object(node, input);
	json = json_to_string(node, FALSE);
	use = ai_tool_use_new_from_json_string("h1", "render_html", json);
	return ai_tool_executor_execute(executor, use, NULL, error);
}

static void
test_render_html(void)
{
	g_autoptr(AiToolExecutor) executor = ai_tool_executor_new_empty();
	g_autoptr(AiHtmlRender) page = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *huge = g_strnfill(AI_HTML_RENDER_MAX_BYTES + 1, 'x');
	g_autofree gchar *answer = NULL;
	guint freed = 0;

	/* Off unless asked for, also with every other feature on. */
	ai_tool_executor_set_features(executor, AI_TOOL_FEATURE_ALL);
	g_assert_false(ai_html_render_register(executor, on_render, &freed, on_freed));
	g_assert_cmpuint(freed, ==, 1);
	g_assert_null(ai_tool_executor_get_tools(executor));

	ai_tool_executor_set_features(executor, AI_TOOL_FEATURE_HTML);
	g_assert_true(ai_html_render_register(executor, on_render, &page, NULL));

	g_assert_null(render(executor, "<p>1</p>", "  ", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	assert_says(error->message, "text_alternative is required");
	g_clear_error(&error);
	g_assert_null(render(executor, huge, "x", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	g_assert_null(render(executor, NULL, "x", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	g_assert_null(page);

	answer = render(executor, "<p>1</p>", "one", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(answer, ==, "The user can now see \"A chart\".");
	g_assert_cmpstr(ai_html_render_get_html(page), ==, "<p>1</p>");
	g_assert_cmpstr(ai_html_render_get_text(page), ==, "one");
	assert_says(ai_html_render_get_csp(page), "connect-src 'none'");

	ai_tool_executor_set_features(executor, AI_TOOL_FEATURE_NONE);
	g_assert_null(render(executor, "<p>1</p>", "one", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED);
}

int
main(int argc, char *argv[])
{
	static const gchar * const leftovers[] = {
		"tools.json", "page.html", "requests.log", "pids.log", "eof", "server", NULL
	};
	g_autofree gchar *script = NULL;
	g_autofree gchar *server = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *json = NULL;
	gsize length = 0;
	gint status;
	guint i;

	sandbox = g_dir_make_tmp("mcp-app-XXXXXX", NULL);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_CONFIG_HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", sandbox, TRUE);
	g_test_init(&argc, &argv, NULL);

	data_dir = in(sandbox, "data");
	config_dir = in(sandbox, "ai-glib");
	config = in(config_dir, "mcp.json");
	server = in(data_dir, "server");
	g_assert_cmpint(g_mkdir(data_dir, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(config_dir, 0700), ==, 0);
	g_assert_true(g_file_get_contents("tests/fixtures/fake-mcp-server.bash", &script, &length, NULL));
	g_assert_true(g_file_set_contents_full(server, script, (gssize)length, G_FILE_SET_CONTENTS_CONSISTENT, 0700, NULL));
	put(data_dir, "tools.json", TOOLS);
	put(data_dir, "page.html", "<p>hi</p>");
	json = g_strdup_printf("{\"mcpServers\":{\"fake\":{\"command\":\"%s\",\"env\":{\"FAKE_MCP_DIR\":\"%s\"}}}}", server, data_dir);
	g_assert_true(g_file_set_contents(config, json, -1, NULL));

	g_test_add_func("/mcp-app/bridge", test_app);
	g_test_add_func("/mcp-app/render-html", test_render_html);
	status = g_test_run();

	for (i = 0; leftovers[i] != NULL; i++)
	{
		g_autofree gchar *path = in(data_dir, leftovers[i]);

		g_unlink(path);
	}
	g_unlink(config);
	g_rmdir(config_dir);
	g_rmdir(data_dir);
	g_rmdir(sandbox);
	g_free(sandbox);
	g_free(data_dir);
	return status;
}
