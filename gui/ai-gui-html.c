/*
 * ai-gui-html.c - A page an agent made, where it can do no harm
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Four walls, each enough by itself:
 *
 *   - the page is in a frame with sandbox="allow-scripts": an origin of its
 *     own, no cookies, no storage, no popups, no way up;
 *   - its Content-Security-Policy is the one the library worked out, and
 *     before the person agreed it has no host in it;
 *   - until then the view's network goes to a proxy that is not there, and
 *     nothing it loads is kept;
 *   - the view goes nowhere: every navigation but the first is refused.
 *
 * Nothing opens by itself, and the only way out of the frame is a message
 * that the library reads (ai_mcp_app_receive()).
 */

#include <string.h>

#include "ai-gui-composer.h"
#include "ai-gui-content.h"
#include "ai-gui-html.h"
#include "ai-gui-i18n.h"
#include "ai-gui-markdown.h"
#include "ai-gui-panel.h"
#include "ai-gui-preview.h"

#ifdef AI_GUI_HAVE_WEBKIT
#include <webkit/webkit.h>
#endif

/* What a call has to show.  By the call's id, for the life of the program:
 * a transcript can be scrolled back to. */
typedef struct
{
	AiHtmlRender *render;
	AiMcpApp     *app;
} Page;

static GHashTable *pages;

static void
page_free(gpointer data)
{
	Page *page = data;

	g_clear_pointer(&page->render, ai_html_render_unref);
	g_clear_object(&page->app);
	g_free(page);
}

static Page *
page_for(const gchar *id)
{
	Page *page;

	if (pages == NULL)
		pages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, page_free);
	page = g_hash_table_lookup(pages, id);
	if (page == NULL)
	{
		page = g_new0(Page, 1);
		g_hash_table_insert(pages, g_strdup(id), page);
	}
	return page;
}

typedef struct
{
	GWeakRef      owner;
	AiGuiHtmlFunc func;
} Listener;

static GPtrArray *listeners;

static void
listener_free(gpointer data)
{
	Listener *listener = data;

	g_weak_ref_clear(&listener->owner);
	g_free(listener);
}

void
ai_gui_html_listen(
	GObject       *owner,
	AiGuiHtmlFunc  func
){
	Listener *listener = g_new0(Listener, 1);

	if (listeners == NULL)
		listeners = g_ptr_array_new_with_free_func(listener_free);
	g_weak_ref_init(&listener->owner, owner);
	listener->func = func;
	g_ptr_array_add(listeners, listener);
}

static void
page_came(const gchar *id)
{
	guint i;

	for (i = listeners != NULL ? listeners->len : 0; i > 0; i--)
	{
		Listener *listener = g_ptr_array_index(listeners, i - 1);
		g_autoptr(GObject) owner = g_weak_ref_get(&listener->owner);

		if (owner == NULL)
			g_ptr_array_remove_index(listeners, i - 1);
		else
			listener->func(owner, id);
	}
}

static void
on_rendered(
	AiHtmlRender *render,
	const gchar  *tool_use_id,
	gpointer      user_data
){
	Page *page;

	if (tool_use_id == NULL)
		return;
	page = page_for(tool_use_id);
	g_clear_pointer(&page->render, ai_html_render_unref);
	page->render = ai_html_render_ref(render);
	page_came(tool_use_id);
}

gboolean
ai_gui_html_available(void)
{
#ifdef AI_GUI_HAVE_WEBKIT
	return TRUE;
#else
	return FALSE;
#endif
}

void
ai_gui_html_watch(AiToolExecutor *executor)
{
	g_return_if_fail(AI_IS_TOOL_EXECUTOR(executor));

	if (!ai_gui_html_available() || g_object_get_data(G_OBJECT(executor), "ai-gui-html") != NULL)
		return;
	g_object_set_data(G_OBJECT(executor), "ai-gui-html", executor);
	ai_tool_executor_set_features(executor, ai_tool_executor_get_features(executor) | AI_TOOL_FEATURE_HTML);
	ai_html_render_register(executor, on_rendered, NULL, NULL);
}

void
ai_gui_html_offer_app(AiMcpApp *app)
{
	Page *page;

	g_return_if_fail(AI_IS_MCP_APP(app));

	if (ai_mcp_app_get_tool_use_id(app) == NULL)
		return;
	page = page_for(ai_mcp_app_get_tool_use_id(app));
	g_set_object(&page->app, app);
	page_came(ai_mcp_app_get_tool_use_id(app));
}

static void
on_app_ready(
	AiMcpTools *tools,
	AiMcpApp   *app,
	gpointer    user_data
){
	ai_gui_html_offer_app(app);
}

void
ai_gui_html_watch_servers(AiMcpTools *tools)
{
	g_return_if_fail(AI_IS_MCP_TOOLS(tools));

	if (!ai_gui_html_available() || g_object_get_data(G_OBJECT(tools), "ai-gui-html") != NULL)
		return;
	g_object_set_data(G_OBJECT(tools), "ai-gui-html", tools);
	g_object_set(tools, "enable-apps", TRUE, NULL);
	g_signal_connect(tools, "app-ready", G_CALLBACK(on_app_ready), NULL);
}

/* ================================================================
 * The walls, as text
 * ================================================================ */

gchar *
ai_gui_html_wrap(const gchar *html)
{
	GString *out = g_string_new(
		"<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>"
		"html,body{margin:0;height:100%;background:transparent}"
		"iframe{border:0;width:100%;height:100%;display:block}"
		"</style></head><body><iframe id=\"page\" sandbox=\"allow-scripts\" referrerpolicy=\"no-referrer\" srcdoc=\"");
	const gchar *p;

	/* In an attribute, so these two are all that can end it. */
	for (p = html != NULL ? html : ""; *p != '\0'; p++)
	{
		if (*p == '&')
			g_string_append(out, "&amp;");
		else if (*p == '"')
			g_string_append(out, "&quot;");
		else
			g_string_append_c(out, *p);
	}
	g_string_append(out,
		"\"></iframe><script>"
		"const page=document.getElementById('page');"
		"window.addEventListener('message',(event)=>{"
		"if(event.source!==page.contentWindow)return;"
		"window.webkit.messageHandlers.bridge.postMessage("
		"typeof event.data==='string'?event.data:JSON.stringify(event.data));});"
		"function fromHost(text){page.contentWindow.postMessage(JSON.parse(text),'*');}"
		"</script></body></html>");
	return g_string_free(out, FALSE);
}

/* A source of a policy that reaches another machine. */
static gboolean
source_is_host(const gchar *source)
{
	static const gchar *const OWN[] = {
		"'none'", "'self'", "'unsafe-inline'", "'unsafe-eval'", "'strict-dynamic'", "'wasm-unsafe-eval'",
		"data:", "blob:", "about:", NULL
	};

	return !g_strv_contains(OWN, source) && !g_str_has_prefix(source, "'nonce-") && !g_str_has_prefix(source, "'sha");
}

gchar *
ai_gui_html_without_network(
	const gchar   *csp,
	gchar       ***out_hosts
){
	g_auto(GStrv) directives = g_strsplit(csp != NULL ? csp : "", ";", -1);
	g_autoptr(GPtrArray) hosts = g_ptr_array_new_with_free_func(g_free);
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; directives[i] != NULL; i++)
	{
		g_auto(GStrv) words = g_strsplit_set(g_strstrip(directives[i]), " \t\r\n", -1);
		guint kept = 0;
		guint j;

		if (words[0] == NULL || *words[0] == '\0')
			continue;
		if (out->len > 0)
			g_string_append(out, "; ");
		g_string_append(out, words[0]);
		for (j = 1; words[j] != NULL; j++)
		{
			if (*words[j] == '\0')
				continue;
			if (source_is_host(words[j]))
			{
				if (!g_ptr_array_find_with_equal_func(hosts, words[j], g_str_equal, NULL))
					g_ptr_array_add(hosts, g_strdup(words[j]));
				continue;
			}
			g_string_append_printf(out, " %s", words[j]);
			kept++;
		}
		/* A directive with nothing left is not one with no limit. */
		if (kept == 0 && words[1] != NULL)
			g_string_append(out, " 'none'");
	}
	if (strstr(out->str, "default-src") == NULL)
		g_string_append(out, out->len > 0 ? "; default-src 'none'" : "default-src 'none'");
	if (out_hosts != NULL)
	{
		if (hosts->len > 0)
		{
			g_ptr_array_add(hosts, NULL);
			*out_hosts = (gchar **)g_ptr_array_free(g_steal_pointer(&hosts), FALSE);
		}
		else
		{
			*out_hosts = NULL;
		}
	}
	return g_string_free(out, FALSE);
}

/* ================================================================
 * The view
 * ================================================================ */

#ifdef AI_GUI_HAVE_WEBKIT

typedef struct
{
	AdwDialog     *dialog;
	GtkWidget     *box;
	GtkWidget     *view;
	GtkWidget     *banner;
	AiMcpApp      *app;
	gchar         *html;
	gchar         *csp;
	gulong         send_id;
	gulong         allow_id;
	gulong         link_id;
	gulong         message_id;
	GPtrArray     *allowed;       /* requests the person agreed to */
	gboolean       loaded;
	gboolean       network;
} PageView;

static void page_view_build(PageView *self);

static void
page_view_free(gpointer data)
{
	PageView *self = data;

	if (self->app != NULL)
	{
		g_clear_signal_handler(&self->send_id, self->app);
		g_clear_signal_handler(&self->allow_id, self->app);
		g_clear_signal_handler(&self->link_id, self->app);
		g_clear_signal_handler(&self->message_id, self->app);
		ai_mcp_app_close(self->app, "closed by the person");
	}
	g_clear_object(&self->app);
	g_ptr_array_unref(self->allowed);
	g_free(self->html);
	g_free(self->csp);
	g_free(self);
}

/* The one page that was put there, and never another. */
static gboolean
on_decide_policy(
	WebKitWebView            *view,
	WebKitPolicyDecision     *decision,
	WebKitPolicyDecisionType  type,
	gpointer                  user_data
){
	PageView *self = user_data;

	if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
	{
		webkit_policy_decision_ignore(decision);
		return TRUE;
	}
	if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
	{
		WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action(
			WEBKIT_NAVIGATION_POLICY_DECISION(decision));
		const gchar *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));

		if (!self->loaded || g_strcmp0(uri, "about:srcdoc") == 0)
		{
			webkit_policy_decision_use(decision);
			return TRUE;
		}
		/* A link somebody clicked is asked about, like any other. */
		if (webkit_navigation_action_is_user_gesture(action) && ai_gui_content_link_kind(uri) == AI_GUI_LINK_WEB)
			ai_gui_link_ask(GTK_WIDGET(view), 40.0, 24.0, uri);
		webkit_policy_decision_ignore(decision);
		return TRUE;
	}
	return FALSE;
}

static gboolean
on_permission(
	WebKitWebView           *view,
	WebKitPermissionRequest *request,
	gpointer                 user_data
){
	webkit_permission_request_deny(request);
	return TRUE;
}

static void
on_load_changed(
	WebKitWebView   *view,
	WebKitLoadEvent  event,
	gpointer         user_data
){
	if (event == WEBKIT_LOAD_FINISHED)
		((PageView *)user_data)->loaded = TRUE;
}

static void
on_bridge(
	WebKitUserContentManager *manager,
	JSCValue                 *value,
	gpointer                  user_data
){
	PageView *self = user_data;
	g_autofree gchar *text = jsc_value_is_string(value) ? jsc_value_to_string(value) : NULL;

	if (text != NULL && self->app != NULL)
		ai_mcp_app_receive(self->app, text);
}

static void
on_send_message(
	AiMcpApp    *app,
	const gchar *json,
	gpointer     user_data
){
	PageView *self = user_data;
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_VALUE);
	g_autofree gchar *literal = NULL;
	g_autofree gchar *script = NULL;

	if (self->view == NULL)
		return;
	/* A JSON string is a JavaScript string, with two characters that used
	 * not to be: they are escaped as well. */
	json_node_set_string(node, json);
	literal = json_to_string(node, FALSE);
	{
		g_auto(GStrv) a = g_strsplit(literal, "\xe2\x80\xa8", -1);
		g_autofree gchar *b = g_strjoinv("\\u2028", a);
		g_auto(GStrv) c = g_strsplit(b, "\xe2\x80\xa9", -1);

		g_free(literal);
		literal = g_strjoinv("\\u2029", c);
	}
	script = g_strdup_printf("fromHost(%s)", literal);
	webkit_web_view_evaluate_javascript(WEBKIT_WEB_VIEW(self->view), script, -1, NULL, NULL, NULL, NULL, NULL);
}

typedef struct
{
	GMainLoop *loop;
	gboolean   yes;
} Ask;

static void
on_allow_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Ask *ask = user_data;

	ask->yes = g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "allow") == 0;
	g_main_loop_quit(ask->loop);
}

/*
 * The page wants something outside itself.  A call to its server is asked
 * about once for each call as it is, and closing the question is a no.  A
 * link shows its address and asks there; words for the model go into the
 * message box, where the person sends them or does not.
 */
static gboolean
on_allow_request(
	AiMcpApp    *app,
	const gchar *method,
	const gchar *detail,
	gpointer     user_data
){
	PageView *self = user_data;
	g_autofree gchar *key = g_strdup_printf("%s\n%s", method, detail != NULL ? detail : "");
	g_autofree gchar *heading = NULL;
	AdwDialog *dialog;
	GtkWidget *label;
	Ask ask = { NULL, FALSE };

	if (g_strcmp0(method, "ui/open-link") == 0 || g_strcmp0(method, "ui/message") == 0)
		return TRUE;
	if (g_strcmp0(method, "tools/call") != 0)
		return FALSE;
	if (g_ptr_array_find_with_equal_func(self->allowed, key, g_str_equal, NULL))
		return TRUE;
	heading = g_strdup_printf(_("This page wants %s to do something"), ai_mcp_app_get_server(app));
	dialog = adw_alert_dialog_new(heading, NULL);
	adw_alert_dialog_set_heading_use_markup(ADW_ALERT_DIALOG(dialog), FALSE);
	label = ai_gui_text_label_new(TRUE);
	gtk_label_set_text(GTK_LABEL(label), detail != NULL ? detail : "");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "deny", _("Refuse"), "allow", _("Allow"), NULL);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "deny");
	ask.loop = g_main_loop_new(g_main_context_get_thread_default(), FALSE);

	/* The page cannot go away under its own question. */
	adw_dialog_set_can_close(self->dialog, FALSE);
	adw_alert_dialog_choose(ADW_ALERT_DIALOG(dialog), self->box, NULL, on_allow_answer, &ask);
	g_main_loop_run(ask.loop);
	g_main_loop_unref(ask.loop);
	adw_dialog_set_can_close(self->dialog, TRUE);
	if (ask.yes)
		g_ptr_array_add(self->allowed, g_steal_pointer(&key));
	return ask.yes;
}

static void
on_app_link(
	AiMcpApp    *app,
	const gchar *uri,
	gpointer     user_data
){
	PageView *self = user_data;

	ai_gui_link_ask(self->box, 40.0, 24.0, uri);
}

/* What a page would say for the person goes into the message, to be read
 * and sent, or not. */
static void
on_app_message(
	AiMcpApp    *app,
	const gchar *text,
	gpointer     user_data
){
	PageView *self = user_data;
	GtkRoot *root = gtk_widget_get_root(self->box);

	if (AI_GUI_IS_WINDOW(root))
		ai_gui_window_compose(AI_GUI_WINDOW(root), text);
}

static void
on_network_allowed(
	AdwBanner *banner,
	gpointer   user_data
){
	PageView *self = user_data;

	self->network = TRUE;
	adw_banner_set_revealed(banner, FALSE);
	page_view_build(self);
}

static void
page_view_build(PageView *self)
{
	g_autoptr(WebKitNetworkSession) network = webkit_network_session_new_ephemeral();
	g_autoptr(WebKitUserContentManager) manager = webkit_user_content_manager_new();
	WebKitSettings *settings;
	g_autofree gchar *wrapped = ai_gui_html_wrap(self->html);
	g_auto(GStrv) hosts = NULL;
	g_autofree gchar *closed = ai_gui_html_without_network(self->csp, &hosts);
	g_autofree gchar *outer = NULL;

	if (self->view != NULL)
		gtk_box_remove(GTK_BOX(self->box), self->view);
	self->loaded = FALSE;
	if (!self->network)
	{
		WebKitNetworkProxySettings *nowhere = webkit_network_proxy_settings_new("http://127.0.0.1:1", NULL);

		webkit_network_session_set_proxy_settings(network, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, nowhere);
		webkit_network_proxy_settings_free(nowhere);
	}
	webkit_network_session_set_itp_enabled(network, TRUE);

	/* The frame takes this over, so it is for both; ours needs its own
	 * script and the frame. */
	outer = g_strdup_printf("%s; frame-src 'self' about:", self->network ? self->csp : closed);
	g_signal_connect(manager, "script-message-received::bridge", G_CALLBACK(on_bridge), self);
	webkit_user_content_manager_register_script_message_handler(manager, "bridge", NULL);
	self->view = g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", network, "user-content-manager", manager,
		"default-content-security-policy", outer, NULL);
	settings = webkit_web_view_get_settings(WEBKIT_WEB_VIEW(self->view));
	g_object_set(settings, "enable-developer-extras", FALSE, "enable-webrtc", FALSE, "enable-media-stream", FALSE,
		"enable-webgl", FALSE, "enable-html5-database", FALSE, "enable-html5-local-storage", FALSE,
		"enable-page-cache", FALSE, "javascript-can-open-windows-automatically", FALSE,
		"javascript-can-access-clipboard", FALSE, "allow-file-access-from-file-urls", FALSE,
		"allow-universal-access-from-file-urls", FALSE, "allow-modal-dialogs", FALSE, NULL);
	g_signal_connect(self->view, "decide-policy", G_CALLBACK(on_decide_policy), self);
	g_signal_connect(self->view, "permission-request", G_CALLBACK(on_permission), self);
	g_signal_connect(self->view, "load-changed", G_CALLBACK(on_load_changed), self);
	gtk_widget_set_vexpand(self->view, TRUE);
	gtk_box_append(GTK_BOX(self->box), self->view);
	if (!self->network && hosts != NULL)
	{
		g_autofree gchar *all = g_strjoinv(", ", hosts);
		g_autofree gchar *words = g_strdup_printf(_("This page wants to reach %s. It cannot unless you allow it."), all);

		adw_banner_set_title(ADW_BANNER(self->banner), words);
		adw_banner_set_revealed(ADW_BANNER(self->banner), TRUE);
	}
	webkit_web_view_load_html(WEBKIT_WEB_VIEW(self->view), wrapped, "about:blank");
}

static void
page_present(
	GtkWidget *parent,
	Page      *page
){
	PageView *self = g_new0(PageView, 1);
	GtkWidget *view = adw_toolbar_view_new();
	const gchar *title = page->app != NULL ? ai_mcp_app_get_tool(page->app) : ai_html_render_get_title(page->render);

	self->allowed = g_ptr_array_new_with_free_func(g_free);
	self->html = g_strdup(page->app != NULL ? ai_mcp_app_get_html(page->app) : ai_html_render_get_html(page->render));
	self->csp = g_strdup(page->app != NULL ? ai_mcp_app_get_csp(page->app) : ai_html_render_get_csp(page->render));
	self->dialog = adw_dialog_new();
	g_object_set_data_full(G_OBJECT(self->dialog), "ai-page", self, page_view_free);
	adw_dialog_set_title(self->dialog, title != NULL ? title : _("Page"));
	adw_dialog_set_content_width(self->dialog, 1000);
	adw_dialog_set_content_height(self->dialog, 760);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), adw_header_bar_new());
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	self->banner = adw_banner_new("");
	adw_banner_set_use_markup(ADW_BANNER(self->banner), FALSE);
	adw_banner_set_button_label(ADW_BANNER(self->banner), _("Allow"));
	g_signal_connect(self->banner, "button-clicked", G_CALLBACK(on_network_allowed), self);
	gtk_box_append(GTK_BOX(self->box), self->banner);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), self->box);
	adw_dialog_set_child(self->dialog, view);
	if (page->app != NULL)
	{
		self->app = g_object_ref(page->app);
		ai_mcp_app_set_host_context(self->app, adw_style_manager_get_dark(adw_style_manager_get_default())
			? "{\"theme\":\"dark\"}" : "{\"theme\":\"light\"}");
		self->send_id = g_signal_connect(self->app, "send-message", G_CALLBACK(on_send_message), self);
		self->allow_id = g_signal_connect(self->app, "allow-request", G_CALLBACK(on_allow_request), self);
		self->link_id = g_signal_connect(self->app, "open-link", G_CALLBACK(on_app_link), self);
		self->message_id = g_signal_connect(self->app, "user-message", G_CALLBACK(on_app_message), self);
	}
	page_view_build(self);
	adw_dialog_present(self->dialog, parent);
}

static void
on_page_open(
	GtkButton *button,
	gpointer   user_data
){
	Page *page = pages != NULL ? g_hash_table_lookup(pages, user_data) : NULL;

	if (page != NULL)
		page_present(GTK_WIDGET(button), page);
}

#endif /* AI_GUI_HAVE_WEBKIT */

static void
free_id(
	gpointer  data,
	GClosure *closure
){
	g_free(data);
}

static void
on_page_text(
	GtkButton *button,
	gpointer   user_data
){
	Page *page = pages != NULL ? g_hash_table_lookup(pages, user_data) : NULL;

	if (page != NULL && page->render != NULL)
		ai_gui_preview_present_text(GTK_WIDGET(button), ai_html_render_get_title(page->render),
			ai_html_render_get_text(page->render));
}

GtkWidget *
ai_gui_html_card_new(const gchar *tool_use_id)
{
	Page *page = pages != NULL && tool_use_id != NULL ? g_hash_table_lookup(pages, tool_use_id) : NULL;
	GtkWidget *card;
	GtkWidget *label;
	GtkWidget *button;
	const gchar *title;

	if (page == NULL || (page->render == NULL && page->app == NULL))
		return NULL;
	title = page->app != NULL ? ai_mcp_app_get_tool(page->app) : ai_html_render_get_title(page->render);
	card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(card, "ai-card");
	gtk_box_append(GTK_BOX(card), gtk_image_new_from_icon_name("text-html-symbolic"));
	label = gtk_label_new(title != NULL ? title : _("Page"));
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(label, "ai-card-title");
	gtk_widget_set_hexpand(label, TRUE);
	gtk_box_append(GTK_BOX(card), label);
	if (page->render != NULL)
	{
		button = gtk_button_new_with_label(_("As text"));
		gtk_widget_add_css_class(button, "ai-row-button");
		g_signal_connect_data(button, "clicked", G_CALLBACK(on_page_text), g_strdup(tool_use_id), free_id, 0);
		gtk_box_append(GTK_BOX(card), button);
	}
#ifdef AI_GUI_HAVE_WEBKIT
	button = gtk_button_new_with_label(_("Open the page"));
	gtk_widget_add_css_class(button, "ai-row-button");
	g_signal_connect_data(button, "clicked", G_CALLBACK(on_page_open), g_strdup(tool_use_id), free_id, 0);
	gtk_box_append(GTK_BOX(card), button);
#endif
	return card;
}
