/*
 * ai-mcp-app.c - A user interface an MCP server brings for a tool
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "ai-glib.h"
#include "core/ai-json-util.h"
#include "mcp/ai-mcp-app-private.h"

#define APP_PROTOCOL_VERSION "2026-01-26"
#define APP_MAX_HTML         (2 * 1024 * 1024)
#define APP_MAX_MESSAGE      (256 * 1024)
#define APP_MAX_RAW          (1024 * 1024)
#define APP_MAX_DOMAINS      (32)

struct _AiMcpApp
{
	GObject           parent_instance;

	AiMcpLink        *link;
	gchar            *tool;
	gchar            *tool_use_id;
	gchar            *uri;
	gchar            *input;
	gchar            *result;
	guint             call_timeout_ms;
	AiMcpAppDocument *document;

	JsonObject       *context;
	GCancellable     *cancellable;
	gboolean          initialized;
	gboolean          closed;
	gint64            next_id;
};

enum
{
	SIGNAL_SEND_MESSAGE,
	SIGNAL_ALLOW_REQUEST,
	SIGNAL_OPEN_LINK,
	SIGNAL_USER_MESSAGE,
	SIGNAL_MODEL_CONTEXT,
	SIGNAL_SIZE_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/**
 * AiMcpApp:
 *
 * The user interface a tool brings with it, and the messages it exchanges.
 */
G_DEFINE_FINAL_TYPE(AiMcpApp, ai_mcp_app, G_TYPE_OBJECT)

/* ------------------------------------------------------------------
 * The document
 * ------------------------------------------------------------------ */

void
ai_mcp_app_document_free(gpointer data)
{
	AiMcpAppDocument *document = (AiMcpAppDocument *)data;

	if (document == NULL)
		return;
	g_free(document->html);
	g_free(document->csp);
	g_free(document);
}

/*
 * An origin -- a scheme, a host that may start with a wildcard label, a
 * port -- and nothing that could end a directive or open a wider one: a policy built
 * from text that was not checked is the server writing its own policy.
 */
static gboolean
origin_usable(const gchar *origin)
{
	static const gchar * const schemes[] = { "https://", "wss://", "http://", "ws://", NULL };
	const gchar *host = NULL;
	const gchar *p;
	guint        i;

	for (i = 0; schemes[i] != NULL; i++)
		if (g_str_has_prefix(origin, schemes[i]))
			host = origin + strlen(schemes[i]);
	if (host == NULL)
		return FALSE;
	if (g_str_has_prefix(host, "*."))
		host += 2;
	if (*host == '\0' || strlen(host) > 255)
		return FALSE;
	for (p = host; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != ':')
			return FALSE;
	return TRUE;
}

/* " https://a https://b", or "" */
static gchar *
origins(
	JsonObject  *csp,
	const gchar *member
){
	g_autoptr(GString) out = g_string_new(NULL);
	JsonArray         *array = ai_json_get_array(csp, member);
	guint              i;

	for (i = 0; array != NULL && i < MIN(json_array_get_length(array), APP_MAX_DOMAINS); i++)
	{
		const gchar *origin = ai_json_array_get_string(array, i, "");

		if (origin_usable(origin))
			g_string_append_printf(out, " %s", origin);
		else
			g_debug("MCP app: an entry of csp.%s is not an origin and is left out", member);
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gchar *
build_csp(JsonObject *csp)
{
	g_autofree gchar *connect = origins(csp, "connectDomains");
	g_autofree gchar *load = origins(csp, "resourceDomains");
	g_autofree gchar *frame = origins(csp, "frameDomains");

	/* baseUriDomains is not honoured: a host may be stricter, and a
	 * moved base turns every relative link into a way out. */
	return g_strdup_printf(
		"default-src 'none'; script-src 'self' 'unsafe-inline'%s; style-src 'self' 'unsafe-inline'%s; "
		"img-src 'self' data:%s; font-src 'self' data:%s; media-src 'self' data:%s; "
		"connect-src%s; frame-src%s; object-src 'none'; form-action 'none'; base-uri 'none'",
		load, load, load, load, load,
		*connect != '\0' ? connect : " 'none'",
		*frame != '\0' ? frame : " 'none'");
}

gpointer
ai_mcp_app_document_convert(
	JsonNode  *result,
	gpointer   data,
	GError   **error
){
	AiMcpAppDocument *document;
	JsonObject       *object = JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
	JsonObject       *item = ai_json_array_get_object(ai_json_get_array(object, "contents"), 0);
	JsonObject       *ui = ai_json_get_object(ai_json_get_object(item, "_meta"), "ui");
	JsonObject       *permissions = ai_json_get_object(ui, "permissions");
	const gchar      *text = ai_json_get_string(item, "text", NULL);
	g_autofree gchar *mime = g_strdup(ai_json_get_string(item, "mimeType", ""));
	g_autofree gchar *html = NULL;
	gchar            *from;
	gchar            *to;

	(void)data;

	/* The parameter may be written with a space before it. */
	for (from = to = mime; *from != '\0'; from++)
		if (*from != ' ')
			*to++ = *from;
	*to = '\0';
	if (g_ascii_strcasecmp(mime, AI_MCP_APP_MIME_TYPE) != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		            "the app's document is not " AI_MCP_APP_MIME_TYPE);
		return NULL;
	}

	if (text != NULL)
	{
		if (strlen(text) <= APP_MAX_HTML)
			html = g_strdup(text);
	}
	else
	{
		g_autoptr(GBytes) bytes = ai_mcp_decode_base64(ai_json_get_string(item, "blob", NULL), APP_MAX_HTML);

		if (bytes != NULL && memchr(g_bytes_get_data(bytes, NULL), '\0', g_bytes_get_size(bytes)) == NULL)
			html = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	}
	if (html == NULL || *html == '\0' || !g_utf8_validate(html, -1, NULL))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                    "the app's document is missing, larger than 2 MiB or not UTF-8");
		return NULL;
	}

	document = g_new0(AiMcpAppDocument, 1);
	document->html = (gchar *)g_steal_pointer(&html);
	document->csp = build_csp(ai_json_get_object(ui, "csp"));
	document->prefers_border = ai_json_get_boolean(ui, "prefersBorder", FALSE);
	if (ai_json_get_node(permissions, "camera") != NULL)
		document->permissions |= AI_MCP_APP_PERMISSION_CAMERA;
	if (ai_json_get_node(permissions, "microphone") != NULL)
		document->permissions |= AI_MCP_APP_PERMISSION_MICROPHONE;
	if (ai_json_get_node(permissions, "geolocation") != NULL)
		document->permissions |= AI_MCP_APP_PERMISSION_GEOLOCATION;
	if (ai_json_get_node(permissions, "clipboardWrite") != NULL)
		document->permissions |= AI_MCP_APP_PERMISSION_CLIPBOARD_WRITE;
	return document;
}

/* ------------------------------------------------------------------
 * The bridge
 * ------------------------------------------------------------------ */

static void
app_send_text(
	AiMcpApp    *self,
	const gchar *json
){
	if (!self->closed)
		g_signal_emit(self, signals[SIGNAL_SEND_MESSAGE], 0, json);
}

/* `"ID"` or `7`: the id as it came. */
static gchar *
id_text(JsonObject *message)
{
	JsonNode *node = ai_json_get_node(message, "id");

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return NULL;
	if (json_node_get_value_type(node) != G_TYPE_STRING && json_node_get_value_type(node) != G_TYPE_INT64)
		return NULL;
	return json_to_string(node, FALSE);
}

/* @result is JSON text, spliced in rather than parsed again. */
static void
app_answer(
	AiMcpApp    *self,
	const gchar *id,
	const gchar *result
){
	g_autofree gchar *text = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":%s}", id, result);

	app_send_text(self, text);
}

static void
app_refuse(
	AiMcpApp    *self,
	const gchar *id,
	gint         code,
	const gchar *message
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);
	g_autofree gchar   *quoted = NULL;
	g_autofree gchar   *text = NULL;

	json_node_set_string(node, message);
	quoted = json_to_string(node, FALSE);
	text = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":%d,\"message\":%s}}", id, code, quoted);
	app_send_text(self, text);
}

static void
app_notify(
	AiMcpApp    *self,
	const gchar *method,
	const gchar *params
){
	g_autofree gchar *text = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"method\":\"%s\",\"params\":%s}", method, params);

	app_send_text(self, text);
}

static gchar *
object_text(JsonObject *object)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

	json_node_set_object(node, object);
	return json_to_string(node, FALSE);
}

/* Nobody listening means no: the default of the signal is FALSE. */
static gboolean
app_allowed(
	AiMcpApp    *self,
	const gchar *method,
	const gchar *detail
){
	gboolean allowed = FALSE;

	g_signal_emit(self, signals[SIGNAL_ALLOW_REQUEST], 0, method, detail, &allowed);
	/* A handler that asked a person ran a loop; the app may be gone. */
	return allowed && !self->closed;
}

static JsonObject *
app_host_context(AiMcpApp *self)
{
	g_autoptr(AiMcpSnapshot) snapshot = ai_mcp_link_dup_snapshot(self->link);
	const AiMcpToolInfo     *info = ai_mcp_snapshot_find_tool(snapshot, self->tool);
	JsonObject              *context = json_object_new();
	JsonObject              *tool_info = json_object_new();
	JsonObject              *tool = json_object_new();
	JsonArray               *modes = json_array_new();
	g_autoptr(GList)         names = NULL;
	GList                   *l;

	json_array_add_string_element(modes, "inline");
	json_object_set_string_member(context, "displayMode", "inline");
	json_object_set_array_member(context, "availableDisplayModes", modes);

	json_object_set_string_member(tool, "name", self->tool);
	if (info != NULL)
	{
		JsonNode *schema = json_from_string(info->schema, NULL);

		if (info->description != NULL)
			json_object_set_string_member(tool, "description", info->description);
		if (schema != NULL)
			json_object_set_member(tool, "inputSchema", schema);
	}
	json_object_set_object_member(tool_info, "tool", tool);
	json_object_set_object_member(context, "toolInfo", tool_info);

	names = self->context != NULL ? json_object_get_members(self->context) : NULL;
	for (l = names; l != NULL; l = l->next)
		json_object_set_member(context, (const gchar *)l->data,
		                       json_node_copy(json_object_get_member(self->context, (const gchar *)l->data)));
	return context;
}

static void
app_initialize(
	AiMcpApp    *self,
	const gchar *id
){
	g_autoptr(JsonObject) result = json_object_new();
	JsonObject           *capabilities = json_object_new();
	JsonObject           *host = json_object_new();
	g_autofree gchar     *text = NULL;

	json_object_set_object_member(capabilities, "openLinks", json_object_new());
	json_object_set_object_member(capabilities, "serverTools", json_object_new());
	json_object_set_object_member(capabilities, "serverResources", json_object_new());
	json_object_set_object_member(capabilities, "logging", json_object_new());
	json_object_set_string_member(host, "name", "ai-glib");
	json_object_set_string_member(host, "version", AI_GLIB_PACKAGE_VERSION);

	json_object_set_string_member(result, "protocolVersion", APP_PROTOCOL_VERSION);
	json_object_set_object_member(result, "hostCapabilities", capabilities);
	json_object_set_object_member(result, "hostInfo", host);
	json_object_set_object_member(result, "hostContext", app_host_context(self));

	text = object_text(result);
	app_answer(self, id, text);
}

/* The result as it came, for the app to read. */
static gpointer
raw_convert(
	JsonNode  *result,
	gpointer   data,
	GError   **error
){
	gchar *text = json_to_string(result, FALSE);

	(void)data;

	if (strlen(text) > APP_MAX_RAW)
	{
		g_free(text);
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "the answer is larger than 1 MiB");
		return NULL;
	}
	return text;
}

typedef struct
{
	AiMcpApp *app;
	gchar    *id;
} Forwarded;

static void
on_forwarded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Forwarded        *forwarded = (Forwarded *)data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = (gchar *)ai_mcp_link_request_finish(result, &error);

	(void)source;

	if (text != NULL)
		app_answer(forwarded->app, forwarded->id, text);
	else
		app_refuse(forwarded->app, forwarded->id, -32000, error->message);

	g_object_unref(forwarded->app);
	g_free(forwarded->id);
	g_free(forwarded);
}

static void
app_forward(
	AiMcpApp    *self,
	const gchar *id,
	const gchar *method,
	JsonObject  *params
){
	Forwarded        *forwarded = g_new0(Forwarded, 1);
	g_autofree gchar *text = object_text(params);

	forwarded->app = g_object_ref(self);
	forwarded->id = g_strdup(id);
	ai_mcp_link_request_async(self->link, method, text, self->call_timeout_ms, raw_convert, NULL, NULL,
	                          g_free, self->cancellable, on_forwarded, forwarded);
}

/* An app reaches its own server, and only the tools meant for it. */
static void
app_call_tool(
	AiMcpApp    *self,
	const gchar *id,
	JsonObject  *params
){
	g_autoptr(AiMcpSnapshot) snapshot = ai_mcp_link_dup_snapshot(self->link);
	const gchar             *name = ai_json_get_string(params, "name", NULL);
	const AiMcpToolInfo     *info = name != NULL ? ai_mcp_snapshot_find_tool(snapshot, name) : NULL;
	JsonObject              *arguments = ai_json_get_object(params, "arguments");
	g_autoptr(JsonObject)    call = json_object_new();
	g_autofree gchar        *detail = NULL;

	if (info == NULL || !info->for_app)
	{
		app_refuse(self, id, -32602, "no such tool for this app");
		return;
	}
	json_object_set_string_member(call, "name", info->name);
	json_object_set_object_member(call, "arguments", arguments != NULL ? json_object_ref(arguments) : json_object_new());
	detail = object_text(call);
	if (!app_allowed(self, "tools/call", detail))
		app_refuse(self, id, -32000, "the user did not allow this");
	else
		app_forward(self, id, "tools/call", call);
}

static void
app_open_link(
	AiMcpApp    *self,
	const gchar *id,
	JsonObject  *params
){
	const gchar     *url = ai_json_get_string(params, "url", "");
	g_autoptr(GUri)  uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

	/* Never file:, never a scheme some other program has registered. */
	if (uri == NULL || strlen(url) > 4096 ||
	    (g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") != 0 &&
	     g_ascii_strcasecmp(g_uri_get_scheme(uri), "http") != 0))
		app_refuse(self, id, -32000, "only http and https links can be opened");
	else if (!app_allowed(self, "ui/open-link", url))
		app_refuse(self, id, -32000, "the user did not allow this");
	else
	{
		g_signal_emit(self, signals[SIGNAL_OPEN_LINK], 0, url);
		app_answer(self, id, "{}");
	}
}

static void
app_user_message(
	AiMcpApp    *self,
	const gchar *id,
	JsonObject  *params
){
	JsonObject  *content = ai_json_get_object(params, "content");
	const gchar *text = NULL;

	/* One block in the specification, a list in some apps. */
	if (content == NULL)
		content = ai_json_array_get_object(ai_json_get_array(params, "content"), 0);
	if (content != NULL && g_strcmp0(ai_json_get_string(content, "type", NULL), "text") == 0)
		text = ai_json_get_string(content, "text", NULL);

	if (text == NULL || *text == '\0' || strlen(text) > 16384)
		app_refuse(self, id, -32602, "content must be one text block of at most 16 KiB");
	else if (!app_allowed(self, "ui/message", text))
		app_refuse(self, id, -32000, "the user did not allow this");
	else
	{
		g_signal_emit(self, signals[SIGNAL_USER_MESSAGE], 0, text);
		app_answer(self, id, "{}");
	}
}

static void
app_model_context(
	AiMcpApp    *self,
	const gchar *id,
	JsonObject  *params
){
	g_autoptr(JsonNode)  node = NULL;
	AiMcpCallResult     *mapped;
	g_autofree gchar    *text = NULL;

	/* The same shape as a tool result: content and structuredContent. */
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, params);
	mapped = (AiMcpCallResult *)ai_mcp_call_result_convert(node, NULL, NULL);
	text = mapped != NULL ? ai_mcp_bounded_text(mapped->text, 16384) : g_strdup("");
	ai_mcp_call_result_free(mapped);

	if (!app_allowed(self, "ui/update-model-context", text))
	{
		app_refuse(self, id, -32000, "the user did not allow this");
		return;
	}
	g_signal_emit(self, signals[SIGNAL_MODEL_CONTEXT], 0, text);
	app_answer(self, id, "{}");
}

static void
app_notification(
	AiMcpApp    *self,
	const gchar *method,
	JsonObject  *params
){
	if (g_str_equal(method, "ui/notifications/initialized"))
	{
		g_autofree gchar *input = NULL;

		if (self->initialized)
			return;
		self->initialized = TRUE;
		input = g_strdup_printf("{\"arguments\":%s}", self->input);
		app_notify(self, "ui/notifications/tool-input", input);
		if (self->result != NULL)
			app_notify(self, "ui/notifications/tool-result", self->result);
	}
	else if (g_str_equal(method, "ui/notifications/size-changed"))
	{
		gdouble width = ai_json_get_double(params, "width", 0.0);
		gdouble height = ai_json_get_double(params, "height", 0.0);

		g_signal_emit(self, signals[SIGNAL_SIZE_CHANGED], 0,
		              (gint)CLAMP(width, 0.0, 16384.0), (gint)CLAMP(height, 0.0, 16384.0));
	}
	/* notifications/message is the app's log; nothing else is known. */
}

/**
 * ai_mcp_app_receive:
 * @self: an #AiMcpApp
 * @json: one message the page posted, as JSON text
 *
 * Hands a message from the page to the app. Answers and notifications
 * come back through #AiMcpApp::send-message.
 *
 * The page is a program from outside. It can do what this list says and
 * nothing else: say hello, ping, report its size, read a resource of its
 * own server, and -- each time only when #AiMcpApp::allow-request says
 * yes -- call a tool of its own server, open an http or https link, put a
 * message to the model or change what the model is told. Anything else is
 * answered with an error.
 */
void
ai_mcp_app_receive(
	AiMcpApp    *self,
	const gchar *json
){
	g_autoptr(AiMcpApp)   keep = NULL;
	g_autoptr(JsonNode)   root = NULL;
	g_autoptr(JsonObject) params = NULL;
	g_autofree gchar     *id = NULL;
	JsonObject           *message;
	const gchar          *method;

	g_return_if_fail(AI_IS_MCP_APP(self));
	g_return_if_fail(json != NULL);

	if (self->closed || strlen(json) > APP_MAX_MESSAGE)
		return;
	root = json_from_string(json, NULL);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return;

	keep = g_object_ref(self);
	message = json_node_get_object(root);
	method = ai_json_get_string(message, "method", NULL);
	params = ai_json_get_object(message, "params") != NULL
		? json_object_ref(ai_json_get_object(message, "params")) : json_object_new();
	id = id_text(message);

	if (method == NULL)
		return;   /* the answer to our teardown */
	if (id == NULL)
	{
		app_notification(self, method, params);
		return;
	}

	if (g_str_equal(method, "ui/initialize"))
		app_initialize(self, id);
	else if (g_str_equal(method, "ping"))
		app_answer(self, id, "{}");
	else if (g_str_equal(method, "ui/request-display-mode"))
		app_answer(self, id, "{\"mode\":\"inline\"}");
	else if (g_str_equal(method, "resources/read"))
	{
		g_autoptr(JsonObject) request = json_object_new();

		json_object_set_string_member(request, "uri", ai_json_get_string(params, "uri", ""));
		app_forward(self, id, "resources/read", request);
	}
	else if (g_str_equal(method, "tools/call"))
		app_call_tool(self, id, params);
	else if (g_str_equal(method, "ui/open-link"))
		app_open_link(self, id, params);
	else if (g_str_equal(method, "ui/message"))
		app_user_message(self, id, params);
	else if (g_str_equal(method, "ui/update-model-context"))
		app_model_context(self, id, params);
	else
		app_refuse(self, id, -32601, "Method not found");
}

/**
 * ai_mcp_app_set_host_context:
 * @self: an #AiMcpApp
 * @json: a JSON object of `HostContext` fields, such as
 *   `{"theme": "dark", "locale": "en-US"}`
 *
 * Tells the page about the place it is shown in. May be called again when
 * something changes; a page that is running is told.
 */
void
ai_mcp_app_set_host_context(
	AiMcpApp    *self,
	const gchar *json
){
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar   *text = NULL;

	g_return_if_fail(AI_IS_MCP_APP(self));
	g_return_if_fail(json != NULL);

	root = json_from_string(json, NULL);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_message("ai_mcp_app_set_host_context: not a JSON object");
		return;
	}
	g_clear_pointer(&self->context, json_object_unref);
	self->context = json_node_dup_object(root);
	if (self->initialized)
	{
		text = json_to_string(root, FALSE);
		app_notify(self, "ui/notifications/host-context-changed", text);
	}
}

/**
 * ai_mcp_app_close:
 * @self: an #AiMcpApp
 * @reason: (nullable): why, for the page
 *
 * Tells the page it is about to go and drops whatever it was waiting for.
 * Call it before the web view is destroyed, and give the page a moment.
 * Nothing it sends afterwards is looked at.
 */
void
ai_mcp_app_close(
	AiMcpApp    *self,
	const gchar *reason
){
	g_return_if_fail(AI_IS_MCP_APP(self));

	if (self->closed)
		return;
	if (self->initialized)
	{
		g_autoptr(JsonObject) params = json_object_new();
		g_autofree gchar     *body = NULL;
		g_autofree gchar     *text = NULL;

		json_object_set_string_member(params, "reason", reason != NULL ? reason : "closed");
		body = object_text(params);
		text = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":\"host-%" G_GINT64_FORMAT
		                       "\",\"method\":\"ui/resource-teardown\",\"params\":%s}", ++self->next_id, body);
		app_send_text(self, text);
	}
	self->closed = TRUE;
	g_cancellable_cancel(self->cancellable);
}

/* ------------------------------------------------------------------
 * The object
 * ------------------------------------------------------------------ */

static void
ai_mcp_app_finalize(GObject *object)
{
	AiMcpApp *self = AI_MCP_APP(object);

	ai_mcp_link_unref(self->link);
	g_free(self->tool);
	g_free(self->tool_use_id);
	g_free(self->uri);
	g_free(self->input);
	g_free(self->result);
	ai_mcp_app_document_free(self->document);
	g_clear_pointer(&self->context, json_object_unref);
	g_object_unref(self->cancellable);
	G_OBJECT_CLASS(ai_mcp_app_parent_class)->finalize(object);
}

static void
ai_mcp_app_class_init(AiMcpAppClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_mcp_app_finalize;

	/**
	 * AiMcpApp::send-message:
	 * @self: the #AiMcpApp
	 * @json: a JSON-RPC message
	 *
	 * Post @json to the page, parsed, with `postMessage()`.
	 */
	signals[SIGNAL_SEND_MESSAGE] =
		g_signal_new("send-message", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiMcpApp::allow-request:
	 * @self: the #AiMcpApp
	 * @method: `tools/call`, `ui/open-link`, `ui/message` or
	 *   `ui/update-model-context`
	 * @detail: what it is about: the call as JSON, the URL, or the text
	 *
	 * The page wants something that reaches outside it. With no handler
	 * the answer is no. A handler that asks the person runs its own loop,
	 * as for #AiToolExecutor::approval-requested.
	 *
	 * Returns: %TRUE to allow this one request
	 */
	signals[SIGNAL_ALLOW_REQUEST] =
		g_signal_new("allow-request", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0,
		             g_signal_accumulator_true_handled, NULL, NULL,
		             G_TYPE_BOOLEAN, 2, G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * AiMcpApp::open-link:
	 * @self: the #AiMcpApp
	 * @url: an http or https URL that was allowed
	 *
	 * Open @url in the user's browser.
	 */
	signals[SIGNAL_OPEN_LINK] =
		g_signal_new("open-link", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiMcpApp::user-message:
	 * @self: the #AiMcpApp
	 * @text: what the page wants said, which was allowed
	 *
	 * Send @text to the model as the person's next message.
	 */
	signals[SIGNAL_USER_MESSAGE] =
		g_signal_new("user-message", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiMcpApp::model-context:
	 * @self: the #AiMcpApp
	 * @text: what the page wants the model to know, which was allowed;
	 *   it replaces what the page said before
	 *
	 * Add @text to the next turn, labelled as coming from the page.
	 */
	signals[SIGNAL_MODEL_CONTEXT] =
		g_signal_new("model-context", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * AiMcpApp::size-changed:
	 * @self: the #AiMcpApp
	 * @width: in pixels, 0 when the page did not say
	 * @height: in pixels, 0 when the page did not say
	 *
	 * The page says how large it is.
	 */
	signals[SIGNAL_SIZE_CHANGED] =
		g_signal_new("size-changed", AI_TYPE_MCP_APP, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, G_TYPE_INT, G_TYPE_INT);
}

static void
ai_mcp_app_init(AiMcpApp *self)
{
	self->cancellable = g_cancellable_new();
}

AiMcpApp *
ai_mcp_app_new_internal(
	AiMcpLink        *link,
	const gchar      *tool,
	const gchar      *tool_use_id,
	const gchar      *uri,
	const gchar      *input,
	const gchar      *result,
	guint             call_timeout_ms,
	AiMcpAppDocument *document
){
	AiMcpApp *self = (AiMcpApp *)g_object_new(AI_TYPE_MCP_APP, NULL);

	self->link = ai_mcp_link_ref(link);
	self->tool = g_strdup(tool);
	self->tool_use_id = g_strdup(tool_use_id);
	self->uri = g_strdup(uri);
	self->input = g_strdup(input);
	self->result = g_strdup(result);
	self->call_timeout_ms = call_timeout_ms;
	self->document = document;

	return self;
}

/**
 * ai_mcp_app_get_server:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none): the server it came from
 */
const gchar *
ai_mcp_app_get_server(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return ai_mcp_link_get_name(self->link);
}

/**
 * ai_mcp_app_get_tool:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none): the tool it shows, by the server's name for it
 */
const gchar *
ai_mcp_app_get_tool(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->tool;
}

/**
 * ai_mcp_app_get_tool_use_id:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none) (nullable): the call it belongs to
 */
const gchar *
ai_mcp_app_get_tool_use_id(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->tool_use_id;
}

/**
 * ai_mcp_app_get_uri:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none): the `ui://` resource it was read from
 */
const gchar *
ai_mcp_app_get_uri(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->uri;
}

/**
 * ai_mcp_app_get_html:
 * @self: an #AiMcpApp
 *
 * The document. It is untrusted: show it in a sandboxed view with an
 * origin of its own, under the policy of ai_mcp_app_get_csp().
 *
 * Returns: (transfer none): the HTML
 */
const gchar *
ai_mcp_app_get_html(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->document->html;
}

/**
 * ai_mcp_app_get_csp:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none): the Content-Security-Policy to show it under,
 *   built from the origins it declares; with none declared it reaches no
 *   network
 */
const gchar *
ai_mcp_app_get_csp(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->document->csp;
}

/**
 * ai_mcp_app_get_permissions:
 * @self: an #AiMcpApp
 *
 * Returns: what it asks for, which is not what it gets
 */
AiMcpAppPermissions
ai_mcp_app_get_permissions(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), AI_MCP_APP_PERMISSION_NONE);

	return self->document->permissions;
}

/**
 * ai_mcp_app_get_prefers_border:
 * @self: an #AiMcpApp
 *
 * Returns: whether it would like a border drawn around it
 */
gboolean
ai_mcp_app_get_prefers_border(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), FALSE);

	return self->document->prefers_border;
}

/**
 * ai_mcp_app_get_input_json:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none): the arguments of the call, as JSON
 */
const gchar *
ai_mcp_app_get_input_json(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->input;
}

/**
 * ai_mcp_app_get_result_json:
 * @self: an #AiMcpApp
 *
 * Returns: (transfer none) (nullable): the tool's whole result, as JSON;
 *   %NULL when it was larger than 1 MiB
 */
const gchar *
ai_mcp_app_get_result_json(AiMcpApp *self)
{
	g_return_val_if_fail(AI_IS_MCP_APP(self), NULL);

	return self->result;
}
