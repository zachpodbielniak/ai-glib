/*
 * ai-mcp-link.c - One connection to one MCP server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything marked "I/O thread" runs on the AiMcpIo's own context.  The
 * only state other threads see is the published snapshot, under the lock.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include "ai-glib.h"
#include "core/ai-json-util.h"
#include "core/ai-subprocess-util.h"
#include "mcp/ai-mcp-link-private.h"
#include "mcp/ai-mcp-types-private.h"

#define LINK_MAX_MESSAGE     (8 * 1024 * 1024)
#define LINK_MAX_BAD         (100)     /* unusable messages before giving up */
#define LINK_MAX_ITEMS       (1000)    /* of one kind */
#define LINK_MAX_PAGES       (50)
#define LINK_MAX_SCHEMA      (64 * 1024)
#define LINK_MAX_DESCRIPTION (4096)
#define LINK_MAX_INSTRUCTION (2048)
#define LINK_MAX_ERROR       (1024)
#define LINK_MAX_RETRIES     (5)
#define LINK_STABLE_US       (60 * G_USEC_PER_SEC)
#define LINK_RELIST_MS       (500)
#define LINK_LIST_TIMEOUT_MS (30000)
#define LINK_STOP_GRACE_MS   (300)     /* stdin closed to SIGTERM */
#define LINK_KILL_GRACE_MS   (2000)    /* SIGTERM to SIGKILL */

/* ------------------------------------------------------------------
 * The I/O thread
 * ------------------------------------------------------------------ */

struct _AiMcpIo
{
	gint          refs;
	GMutex        lock;
	gboolean      closed;
	GMainContext *context;
	GMainLoop    *loop;

	/* I/O thread only: processes on their way out hold the loop open. */
	guint         reapers;
	gboolean      quitting;
};

static gpointer
io_thread(gpointer data)
{
	AiMcpIo *io = (AiMcpIo *)data;

	g_main_context_push_thread_default(io->context);
	g_main_loop_run(io->loop);
	/* What a stopped link still had to hand back. */
	while (g_main_context_iteration(io->context, FALSE))
		;
	g_main_context_pop_thread_default(io->context);
	ai_mcp_io_unref(io);

	return NULL;
}

AiMcpIo *
ai_mcp_io_new(void)
{
	AiMcpIo *io = g_new0(AiMcpIo, 1);

	/* A server that exits while we write must not take us with it. */
	ai_subprocess_ignore_sigpipe();

	io->refs = 2;   /* the caller's and the thread's */
	g_mutex_init(&io->lock);
	io->context = g_main_context_new();
	io->loop = g_main_loop_new(io->context, FALSE);
	g_thread_unref(g_thread_new("ai-mcp", io_thread, io));

	return io;
}

AiMcpIo *
ai_mcp_io_ref(AiMcpIo *io)
{
	g_atomic_int_inc(&io->refs);
	return io;
}

void
ai_mcp_io_unref(AiMcpIo *io)
{
	if (!g_atomic_int_dec_and_test(&io->refs))
		return;

	g_main_loop_unref(io->loop);
	g_main_context_unref(io->context);
	g_mutex_clear(&io->lock);
	g_free(io);
}

static void
io_attach(
	AiMcpIo     *io,
	GSourceFunc  func,
	gpointer     data
){
	g_autoptr(GSource) source = g_idle_source_new();

	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, func, data, NULL);
	g_source_attach(source, io->context);
}

gboolean
ai_mcp_io_post(
	AiMcpIo     *io,
	GSourceFunc  func,
	gpointer     data
){
	g_mutex_lock(&io->lock);
	if (io->closed)
	{
		g_mutex_unlock(&io->lock);
		return FALSE;
	}
	/* Under the lock: nothing is attached behind the quit. */
	io_attach(io, func, data);
	g_mutex_unlock(&io->lock);

	return TRUE;
}

static gboolean
io_quit_cb(gpointer data)
{
	AiMcpIo *io = (AiMcpIo *)data;

	io->quitting = TRUE;
	if (io->reapers == 0)
		g_main_loop_quit(io->loop);
	return G_SOURCE_REMOVE;
}

void
ai_mcp_io_quit(AiMcpIo *io)
{
	g_mutex_lock(&io->lock);
	if (!io->closed)
	{
		io->closed = TRUE;
		io_attach(io, io_quit_cb, io);
	}
	g_mutex_unlock(&io->lock);
}

/* ------------------------------------------------------------------
 * Snapshots
 * ------------------------------------------------------------------ */

static void
tool_info_free(gpointer data)
{
	AiMcpToolInfo *tool = (AiMcpToolInfo *)data;

	g_free(tool->name);
	g_free(tool->title);
	g_free(tool->description);
	g_free(tool->schema);
	g_free(tool->ui_uri);
	g_free(tool);
}

static void
snapshot_clear(gpointer data)
{
	AiMcpSnapshot *snapshot = (AiMcpSnapshot *)data;

	g_free(snapshot->error);
	g_free(snapshot->instructions);
	g_free(snapshot->server_name);
	g_free(snapshot->server_version);
	g_clear_pointer(&snapshot->tools, g_ptr_array_unref);
	g_clear_pointer(&snapshot->prompts, g_ptr_array_unref);
	g_clear_pointer(&snapshot->resources, g_ptr_array_unref);
}

AiMcpSnapshot *
ai_mcp_snapshot_ref(AiMcpSnapshot *snapshot)
{
	return g_atomic_rc_box_acquire(snapshot);
}

void
ai_mcp_snapshot_unref(AiMcpSnapshot *snapshot)
{
	if (snapshot != NULL)
		g_atomic_rc_box_release_full(snapshot, snapshot_clear);
}

const AiMcpToolInfo *
ai_mcp_snapshot_find_tool(
	AiMcpSnapshot *snapshot,
	const gchar   *name
){
	guint i;

	for (i = 0; snapshot != NULL && snapshot->tools != NULL && i < snapshot->tools->len; i++)
	{
		const AiMcpToolInfo *tool = (const AiMcpToolInfo *)g_ptr_array_index(snapshot->tools, i);

		if (g_strcmp0(tool->name, name) == 0)
			return tool;
	}
	return NULL;
}

/* ------------------------------------------------------------------
 * The link
 * ------------------------------------------------------------------ */

/* @result or @error, never both; borrowed. */
typedef void (*LinkReply)(AiMcpLink *link, JsonNode *result, const GError *error, gpointer data);

typedef struct
{
	AiMcpLink      *link;      /* borrowed: a pending one never outlives it */
	gint64          id;        /* 0 while it waits for the server to be ready */
	gchar          *method;
	JsonNode       *params;
	guint           timeout_ms;
	GSource        *timer;
	GSource        *cancel;
	GCancellable   *sent;      /* what carries it: dropped with it */
	LinkReply       reply;
	gpointer        data;
	GDestroyNotify  data_free;
} Pending;

struct _AiMcpLink
{
	gint              refs;
	AiMcpIo          *io;
	AiMcpLinkConfig  *config;
	AiMcpPoke         poke;
	gpointer          poke_data;
	GDestroyNotify    poke_free;

	GMutex            lock;
	AiMcpSnapshot    *snapshot;

	/* I/O thread only from here on. */
	McpTransport     *transport;
	gulong            handlers[3];
	GSubprocess      *process;
	GCancellable     *run;          /* this run's reads */
	GString          *stderr_tail;
	gchar            *last_error;   /* what the transport said last */
	GHashTable       *pending;      /* id -> Pending */
	GQueue            waiting;      /* Pending, not sent yet */
	GPtrArray        *starting;     /* GTask */
	GSource          *start_timer;
	GSource          *retry_timer;
	GSource          *relist_timer;
	gint64            next_id;
	gint64            ready_since;
	guint             failures;
	guint             bad_messages;
	guint             relist;       /* bits of ListKind */
	gboolean          has_tools;
	gboolean          has_prompts;
	gboolean          has_resources;
	gboolean          closed;
};

typedef enum
{
	LIST_TOOLS = 0,
	LIST_PROMPTS,
	LIST_RESOURCES,
	N_LISTS
} ListKind;

static void link_start(AiMcpLink *link);
static void link_fail(AiMcpLink *link, const gchar *message, gboolean retry);
static void link_list(AiMcpLink *link, ListKind kind);

void
ai_mcp_link_config_free(AiMcpLinkConfig *config)
{
	if (config == NULL)
		return;

	g_free(config->name);
	g_strfreev(config->argv);
	g_strfreev(config->env);
	g_free(config->cwd);
	g_free(config->url);
	g_strfreev(config->headers);
	g_free(config->root_dir);
	g_free(config);
}

static void
clear_source(GSource **source)
{
	if (*source != NULL)
	{
		g_source_destroy(*source);
		g_source_unref(*source);
		*source = NULL;
	}
}

/* A held timer on the I/O context. */
static GSource *
link_timer(
	AiMcpLink   *link,
	guint        ms,
	GSourceFunc  func,
	gpointer     data
){
	GSource *source = g_timeout_source_new(ms);

	g_source_set_callback(source, func, data, NULL);
	g_source_attach(source, link->io->context);

	return source;
}

AiMcpLink *
ai_mcp_link_new(
	AiMcpIo         *io,
	AiMcpLinkConfig *config,
	AiMcpPoke        poke,
	gpointer         data,
	GDestroyNotify   data_free
){
	AiMcpLink *link = g_new0(AiMcpLink, 1);

	link->refs = 1;
	link->io = ai_mcp_io_ref(io);
	link->config = config;
	link->poke = poke;
	link->poke_data = data;
	link->poke_free = data_free;
	g_mutex_init(&link->lock);
	link->snapshot = g_atomic_rc_box_new0(AiMcpSnapshot);
	link->snapshot->state = AI_MCP_SERVER_STOPPED;
	link->pending = g_hash_table_new(g_int64_hash, g_int64_equal);
	g_queue_init(&link->waiting);
	link->starting = g_ptr_array_new();
	link->stderr_tail = g_string_new(NULL);

	return link;
}

AiMcpLink *
ai_mcp_link_ref(AiMcpLink *link)
{
	g_atomic_int_inc(&link->refs);
	return link;
}

void
ai_mcp_link_unref(AiMcpLink *link)
{
	if (link == NULL || !g_atomic_int_dec_and_test(&link->refs))
		return;

	/* The owner stops a link before it lets go of it, and stopping is
	 * what emptied these. */
	g_warn_if_fail(link->transport == NULL);
	g_hash_table_unref(link->pending);
	g_ptr_array_unref(link->starting);
	g_string_free(link->stderr_tail, TRUE);
	g_free(link->last_error);
	ai_mcp_snapshot_unref(link->snapshot);
	ai_mcp_link_config_free(link->config);
	if (link->poke_free != NULL)
		link->poke_free(link->poke_data);
	g_mutex_clear(&link->lock);
	ai_mcp_io_unref(link->io);
	g_free(link);
}

const gchar *
ai_mcp_link_get_name(AiMcpLink *link)
{
	return link->config->name;
}

AiMcpSnapshot *
ai_mcp_link_dup_snapshot(AiMcpLink *link)
{
	AiMcpSnapshot *snapshot;

	g_mutex_lock(&link->lock);
	snapshot = ai_mcp_snapshot_ref(link->snapshot);
	g_mutex_unlock(&link->lock);

	return snapshot;
}

/* A new snapshot holding what the current one does. */
static AiMcpSnapshot *
snapshot_edit(AiMcpLink *link)
{
	AiMcpSnapshot *old = link->snapshot;
	AiMcpSnapshot *copy = g_atomic_rc_box_new0(AiMcpSnapshot);

	copy->state = old->state;
	copy->error = g_strdup(old->error);
	copy->instructions = g_strdup(old->instructions);
	copy->server_name = g_strdup(old->server_name);
	copy->server_version = g_strdup(old->server_version);
	copy->tools = old->tools != NULL ? g_ptr_array_ref(old->tools) : NULL;
	copy->prompts = old->prompts != NULL ? g_ptr_array_ref(old->prompts) : NULL;
	copy->resources = old->resources != NULL ? g_ptr_array_ref(old->resources) : NULL;
	copy->skipped_tools = old->skipped_tools;

	return copy;
}

/* Publishes @snapshot (taken) and tells whoever watches. */
static void
snapshot_publish(
	AiMcpLink     *link,
	AiMcpSnapshot *snapshot
){
	AiMcpSnapshot *old;

	g_mutex_lock(&link->lock);
	old = link->snapshot;
	link->snapshot = snapshot;
	g_mutex_unlock(&link->lock);

	ai_mcp_snapshot_unref(old);
	if (link->poke != NULL)
		link->poke(link->poke_data);
}

static void
link_set_state(
	AiMcpLink        *link,
	AiMcpServerState  state,
	const gchar      *error
){
	AiMcpSnapshot *snapshot = snapshot_edit(link);

	snapshot->state = state;
	g_free(snapshot->error);
	snapshot->error = g_strdup(error);
	snapshot_publish(link, snapshot);
}

/* ------------------------------------------------------------------
 * Requests
 * ------------------------------------------------------------------ */

static void
pending_free(Pending *pending)
{
	clear_source(&pending->timer);
	clear_source(&pending->cancel);
	if (pending->sent != NULL)
		g_cancellable_cancel(pending->sent);
	g_clear_object(&pending->sent);
	if (pending->data_free != NULL)
		pending->data_free(pending->data);
	g_clear_pointer(&pending->params, json_node_unref);
	g_free(pending->method);
	g_free(pending);
}

/* Takes @pending out of wherever it is, answers it, frees it. */
static void
pending_finish(
	Pending      *pending,
	JsonNode     *result,
	const GError *error
){
	AiMcpLink *link = pending->link;

	if (pending->id != 0)
		g_hash_table_remove(link->pending, &pending->id);
	else
		g_queue_remove(&link->waiting, pending);

	pending->reply(link, result, error, pending->data);
	pending_free(pending);
}

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	/* (link, id) rather than the Pending, which may be answered first. */
	gpointer         *pair = (gpointer *)data;
	AiMcpLink        *link = (AiMcpLink *)pair[0];
	gint64           *id = (gint64 *)pair[1];
	g_autoptr(GError) error = NULL;

	if (!mcp_transport_send_message_finish(MCP_TRANSPORT(source), result, &error) && *id != 0)
	{
		Pending *pending = (Pending *)g_hash_table_lookup(link->pending, id);

		if (pending != NULL)
			pending_finish(pending, NULL, error);
	}

	g_free(id);
	g_free(pair);
	ai_mcp_link_unref(link);
}

/* Takes @message. @id is the request it carries, or 0. */
static void
link_send(
	AiMcpLink    *link,
	JsonObject   *message,
	gint64        id,
	GCancellable *cancellable
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	gpointer *pair;

	json_object_set_string_member(message, "jsonrpc", "2.0");
	json_node_take_object(node, message);

	if (link->transport == NULL)
		return;

	pair = g_new0(gpointer, 2);
	pair[0] = ai_mcp_link_ref(link);
	pair[1] = g_memdup2(&id, sizeof id);
	mcp_transport_send_message_async(link->transport, node, cancellable, on_sent, pair);
}

static void
link_notify(
	AiMcpLink   *link,
	const gchar *method,
	JsonObject  *params
){
	JsonObject *message = json_object_new();

	json_object_set_string_member(message, "method", method);
	if (params != NULL)
		json_object_set_object_member(message, "params", params);
	link_send(link, message, 0, NULL);
}

/* Gives up on @pending: the server is told it may stop working on it. */
static void
pending_abandon(
	Pending     *pending,
	gint         code,
	const gchar *reason
){
	AiMcpLink        *link = pending->link;
	g_autoptr(GError) error = g_error_new_literal(AI_ERROR, code, reason);

	/* The protocol forbids cancelling initialize. */
	if (pending->id != 0 && !g_str_equal(pending->method, "initialize"))
	{
		JsonObject *params = json_object_new();

		json_object_set_int_member(params, "requestId", pending->id);
		json_object_set_string_member(params, "reason", reason);
		link_notify(link, "notifications/cancelled", params);
	}
	pending_finish(pending, NULL, error);
}

static gboolean
on_pending_timeout(gpointer data)
{
	Pending          *pending = (Pending *)data;
	g_autofree gchar *reason = NULL;

	if (pending->id == 0)
		reason = g_strdup_printf("MCP server '%s' did not start in time", pending->link->config->name);
	else
		reason = g_strdup_printf("MCP server '%s' did not answer %s within %u seconds",
		                         pending->link->config->name, pending->method,
		                         MAX(pending->timeout_ms / 1000, 1));
	pending_abandon(pending, AI_ERROR_TIMEOUT, reason);

	/* pending_free() destroyed the source. */
	return G_SOURCE_REMOVE;
}

static gboolean
on_pending_cancelled(
	GCancellable *cancellable,
	gpointer      data
){
	(void)cancellable;

	pending_abandon((Pending *)data, AI_ERROR_CANCELLED, "the call was cancelled");
	return G_SOURCE_REMOVE;
}

/* Puts @pending on the wire. */
static void
pending_send(Pending *pending)
{
	AiMcpLink  *link = pending->link;
	JsonObject *message = json_object_new();

	pending->id = ++link->next_id;
	g_hash_table_insert(link->pending, &pending->id, pending);

	clear_source(&pending->timer);
	pending->timer = link_timer(link, pending->timeout_ms, on_pending_timeout, pending);

	json_object_set_int_member(message, "id", pending->id);
	json_object_set_string_member(message, "method", pending->method);
	if (pending->params != NULL)
		json_object_set_member(message, "params", (JsonNode *)g_steal_pointer(&pending->params));
	pending->sent = g_cancellable_new();
	link_send(link, message, pending->id, pending->sent);
}

static Pending *
pending_new(
	AiMcpLink      *link,
	const gchar    *method,
	JsonNode       *params,
	guint           timeout_ms,
	LinkReply       reply,
	gpointer        data,
	GDestroyNotify  data_free
){
	Pending *pending = g_new0(Pending, 1);

	pending->link = link;
	pending->method = g_strdup(method);
	pending->params = params;
	pending->timeout_ms = MAX(timeout_ms, 1);
	pending->reply = reply;
	pending->data = data;
	pending->data_free = data_free;

	return pending;
}

/* One of the link's own requests. Takes @params. */
static void
link_request(
	AiMcpLink   *link,
	const gchar *method,
	JsonObject  *params,
	guint        timeout_ms,
	LinkReply    reply,
	gpointer     data,
	GDestroyNotify data_free
){
	JsonNode *node = NULL;

	if (params != NULL)
	{
		node = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(node, params);
	}
	pending_send(pending_new(link, method, node, timeout_ms, reply, data, data_free));
}

/* ------------------------------------------------------------------
 * Listing tools, prompts and resources
 * ------------------------------------------------------------------ */

typedef struct
{
	ListKind   kind;
	GPtrArray *found;
	guint      pages;
	guint      skipped;
} Listing;

static const gchar * const list_methods[N_LISTS] = {
	"tools/list", "prompts/list", "resources/list"
};
static const gchar * const list_members[N_LISTS] = {
	"tools", "prompts", "resources"
};

static void
listing_free(gpointer data)
{
	Listing *listing = (Listing *)data;

	g_ptr_array_unref(listing->found);
	g_free(listing);
}

static gchar *
bounded_member(
	JsonObject  *object,
	const gchar *name,
	gsize        max
){
	const gchar *text = ai_json_get_string(object, name, NULL);

	return text != NULL && *text != '\0' ? ai_mcp_bounded_text(text, max) : NULL;
}

/* Claude refuses a whole request over one property name outside this. */
static gboolean
property_names_usable(JsonObject *schema)
{
	JsonObject      *properties = ai_json_get_object(schema, "properties");
	g_autoptr(GList) names = properties != NULL ? json_object_get_members(properties) : NULL;
	GList           *l;

	for (l = names; l != NULL; l = l->next)
	{
		const gchar *name = (const gchar *)l->data;
		gsize        length = strlen(name);

		if (length == 0 || length > 64 ||
		    strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != length)
			return FALSE;
	}
	return TRUE;
}

/* NULL for a tool no provider could be offered. */
static AiMcpToolInfo *
read_tool(JsonObject *object)
{
	AiMcpToolInfo    *tool;
	JsonObject       *annotations = ai_json_get_object(object, "annotations");
	JsonObject       *meta = ai_json_get_object(object, "_meta");
	JsonObject       *ui = ai_json_get_object(meta, "ui");
	JsonObject       *schema = ai_json_get_object(object, "inputSchema");
	JsonArray        *visibility;
	const gchar      *name = ai_json_get_string(object, "name", NULL);
	const gchar      *uri;
	g_autofree gchar *text = NULL;

	if (name == NULL || *name == '\0' || strlen(name) > 256)
		return NULL;
	if (schema != NULL)
	{
		text = json_to_string(json_object_get_member(object, "inputSchema"), FALSE);
		if (strlen(text) > LINK_MAX_SCHEMA || !property_names_usable(schema))
			return NULL;
	}

	tool = g_new0(AiMcpToolInfo, 1);
	tool->name = g_strdup(name);
	tool->title = bounded_member(object, "title", 256);
	if (tool->title == NULL)
		tool->title = bounded_member(annotations, "title", 256);
	tool->description = bounded_member(object, "description", LINK_MAX_DESCRIPTION);
	tool->schema = text != NULL ? (gchar *)g_steal_pointer(&text) : g_strdup("{\"type\":\"object\"}");

	if (ai_json_get_boolean(annotations, "readOnlyHint", FALSE))
		tool->hints |= AI_MCP_HINT_READ_ONLY;
	else if (ai_json_get_boolean(annotations, "destructiveHint", FALSE))
		tool->hints |= AI_MCP_HINT_DESTRUCTIVE;
	if (ai_json_get_boolean(annotations, "idempotentHint", FALSE))
		tool->hints |= AI_MCP_HINT_IDEMPOTENT;
	if (ai_json_get_boolean(annotations, "openWorldHint", FALSE))
		tool->hints |= AI_MCP_HINT_OPEN_WORLD;

	/* The flat key is the extension's own deprecated spelling. */
	uri = ai_json_get_string(ui, "resourceUri", ai_json_get_string(meta, "ui/resourceUri", NULL));
	if (uri != NULL && g_str_has_prefix(uri, "ui://") && strlen(uri) <= 2048)
		tool->ui_uri = g_strdup(uri);

	tool->for_model = TRUE;
	tool->for_app = TRUE;
	visibility = ai_json_get_array(ui, "visibility");
	if (visibility != NULL)
	{
		guint i;

		tool->for_model = FALSE;
		tool->for_app = FALSE;
		for (i = 0; i < json_array_get_length(visibility); i++)
		{
			const gchar *who = ai_json_array_get_string(visibility, i, "");

			if (g_str_equal(who, "model"))
				tool->for_model = TRUE;
			else if (g_str_equal(who, "app"))
				tool->for_app = TRUE;
		}
	}

	return tool;
}

static AiMcpItem *
read_item(
	AiMcpLink  *link,
	JsonObject *object,
	ListKind    kind
){
	AiMcpItem   *item;
	JsonArray   *arguments;
	const gchar *name = ai_json_get_string(object, "name", NULL);
	const gchar *uri = ai_json_get_string(object, "uri", NULL);
	guint        i;

	if (name == NULL || *name == '\0' || strlen(name) > 1024)
		return NULL;
	if (kind == LIST_RESOURCES && (uri == NULL || strlen(uri) > 4096))
		return NULL;

	item = ai_mcp_item_new_internal(kind == LIST_PROMPTS ? AI_MCP_ITEM_PROMPT : AI_MCP_ITEM_RESOURCE);
	item->server = g_strdup(link->config->name);
	item->name = g_strdup(name);
	item->title = bounded_member(object, "title", 256);
	item->description = bounded_member(object, "description", LINK_MAX_DESCRIPTION);
	if (kind == LIST_RESOURCES)
	{
		item->uri = g_strdup(uri);
		item->mime_type = bounded_member(object, "mimeType", 256);
		return item;
	}

	{
		g_autofree gchar *exposed = ai_mcp_exposed_name(link->config->name, name);

		item->command = g_strconcat("mcp__", exposed, NULL);
	}
	arguments = ai_json_get_array(object, "arguments");
	for (i = 0; arguments != NULL && i < MIN(json_array_get_length(arguments), 64); i++)
	{
		JsonObject       *argument = ai_json_array_get_object(arguments, i);
		const gchar      *label = ai_json_get_string(argument, "name", NULL);
		g_autofree gchar *about = NULL;

		if (label == NULL)
			continue;
		about = bounded_member(argument, "description", 1024);
		g_ptr_array_add(item->arguments,
		                ai_mcp_argument_new_internal(label, about,
		                    ai_json_get_boolean(argument, "required", FALSE)));
	}
	return item;
}

static void
link_ready(AiMcpLink *link)
{
	guint i;

	clear_source(&link->start_timer);
	link->ready_since = g_get_monotonic_time();
	link_set_state(link, AI_MCP_SERVER_READY, NULL);

	/* Tasks first: their callers run elsewhere, so nothing re-enters. */
	for (i = 0; i < link->starting->len; i++)
	{
		GTask *task = G_TASK(g_ptr_array_index(link->starting, i));

		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
	}
	g_ptr_array_set_size(link->starting, 0);

	while (!g_queue_is_empty(&link->waiting))
		pending_send((Pending *)g_queue_pop_head(&link->waiting));

	if (link->has_prompts)
		link_list(link, LIST_PROMPTS);
	if (link->has_resources)
		link_list(link, LIST_RESOURCES);
}

static void on_listed(AiMcpLink *link, JsonNode *result, const GError *error, gpointer data);

static void
listing_send(
	AiMcpLink   *link,
	Listing     *listing,
	const gchar *cursor
){
	JsonObject *params = json_object_new();

	if (cursor != NULL)
		json_object_set_string_member(params, "cursor", cursor);
	link_request(link, list_methods[listing->kind], params, LINK_LIST_TIMEOUT_MS,
	             on_listed, listing, NULL);
}

/* Owns @data, which goes on to the next page or is freed here. */
static void
on_listed(
	AiMcpLink    *link,
	JsonNode     *result,
	const GError *error,
	gpointer      data
){
	Listing       *listing = (Listing *)data;
	JsonObject    *object = NULL;
	JsonArray     *array;
	const gchar   *cursor;
	AiMcpSnapshot *snapshot;
	gboolean       starting = link->snapshot->state == AI_MCP_SERVER_STARTING;
	guint          i;

	if (result != NULL && JSON_NODE_HOLDS_OBJECT(result))
		object = json_node_get_object(result);

	if (object == NULL)
	{
		ListKind kind = listing->kind;

		listing_free(listing);
		g_debug("MCP server '%s': %s failed: %s", link->config->name, list_methods[kind],
		        error != NULL ? error->message : "not an object");
		/* Without prompts or resources a server is still useful. */
		if (kind == LIST_TOOLS && starting && link->transport != NULL)
		{
			g_autofree gchar *message = g_strdup_printf("it did not list its tools: %s",
				error != NULL ? error->message : "the answer is not an object");

			link_fail(link, message, TRUE);
		}
		return;
	}

	array = ai_json_get_array(object, list_members[listing->kind]);
	for (i = 0; array != NULL && i < json_array_get_length(array) && listing->found->len < LINK_MAX_ITEMS; i++)
	{
		JsonObject *entry = ai_json_array_get_object(array, i);
		gpointer    item;

		if (listing->kind == LIST_TOOLS)
			item = entry != NULL ? read_tool(entry) : NULL;
		else
			item = entry != NULL ? read_item(link, entry, listing->kind) : NULL;

		if (item != NULL)
			g_ptr_array_add(listing->found, item);
		else
			listing->skipped++;
	}

	cursor = ai_json_get_string(object, "nextCursor", NULL);
	if (cursor != NULL && *cursor != '\0' && ++listing->pages < LINK_MAX_PAGES &&
	    listing->found->len < LINK_MAX_ITEMS)
	{
		listing_send(link, listing, cursor);
		return;
	}

	snapshot = snapshot_edit(link);
	switch (listing->kind)
	{
		case LIST_TOOLS:
			g_clear_pointer(&snapshot->tools, g_ptr_array_unref);
			snapshot->tools = g_ptr_array_ref(listing->found);
			snapshot->skipped_tools = listing->skipped;
			break;
		case LIST_PROMPTS:
			g_clear_pointer(&snapshot->prompts, g_ptr_array_unref);
			snapshot->prompts = g_ptr_array_ref(listing->found);
			break;
		default:
			g_clear_pointer(&snapshot->resources, g_ptr_array_unref);
			snapshot->resources = g_ptr_array_ref(listing->found);
			break;
	}
	snapshot_publish(link, snapshot);

	if (listing->kind == LIST_TOOLS && starting)
		link_ready(link);
	listing_free(listing);
}

static void
link_list(
	AiMcpLink *link,
	ListKind   kind
){
	Listing *listing = g_new0(Listing, 1);

	listing->kind = kind;
	listing->found = g_ptr_array_new_with_free_func(
		kind == LIST_TOOLS ? tool_info_free : (GDestroyNotify)ai_mcp_item_unref);
	listing_send(link, listing, NULL);
}

static gboolean
on_relist(gpointer data)
{
	AiMcpLink *link = (AiMcpLink *)data;
	guint      wanted = link->relist;
	gint       kind;

	clear_source(&link->relist_timer);
	link->relist = 0;
	for (kind = 0; kind < N_LISTS; kind++)
		if (wanted & (1u << kind))
			link_list(link, (ListKind)kind);
	return G_SOURCE_REMOVE;
}

/* One listing per half second however often the server says it changed. */
static void
link_want_relist(
	AiMcpLink *link,
	ListKind   kind
){
	if (link->snapshot->state != AI_MCP_SERVER_READY)
		return;
	link->relist |= 1u << kind;
	if (link->relist_timer == NULL)
		link->relist_timer = link_timer(link, LINK_RELIST_MS, on_relist, link);
}

/* ------------------------------------------------------------------
 * What the server sends
 * ------------------------------------------------------------------ */

static void
handle_server_request(
	AiMcpLink   *link,
	JsonObject  *message,
	const gchar *method
){
	JsonObject *answer = json_object_new();

	/* The id goes back with the type it came with. */
	json_object_set_member(answer, "id", json_node_copy(json_object_get_member(message, "id")));

	if (g_str_equal(method, "ping"))
	{
		json_object_set_object_member(answer, "result", json_object_new());
	}
	else if (g_str_equal(method, "roots/list") && link->config->root_dir != NULL)
	{
		JsonObject       *result = json_object_new();
		JsonArray        *roots = json_array_new();
		g_autofree gchar *uri = g_filename_to_uri(link->config->root_dir, NULL, NULL);

		if (uri != NULL)
		{
			JsonObject *root = json_object_new();

			json_object_set_string_member(root, "uri", uri);
			json_array_add_object_element(roots, root);
		}
		json_object_set_array_member(result, "roots", roots);
		json_object_set_object_member(answer, "result", result);
	}
	else
	{
		/* Sampling and elicitation are not offered, and an unanswered
		 * request would leave the server waiting. */
		JsonObject *error = json_object_new();

		json_object_set_int_member(error, "code", -32601);
		json_object_set_string_member(error, "message", "Method not found");
		json_object_set_object_member(answer, "error", error);
	}
	link_send(link, answer, 0, NULL);
}

static void
handle_notification(
	AiMcpLink   *link,
	const gchar *method
){
	if (g_str_equal(method, "notifications/tools/list_changed"))
		link_want_relist(link, LIST_TOOLS);
	else if (g_str_equal(method, "notifications/prompts/list_changed"))
		link_want_relist(link, LIST_PROMPTS);
	else if (g_str_equal(method, "notifications/resources/list_changed"))
		link_want_relist(link, LIST_RESOURCES);
	/* Logging and progress are not shown anywhere. */
}

static void
link_bad_message(AiMcpLink *link)
{
	if (++link->bad_messages > LINK_MAX_BAD)
		link_fail(link, "it keeps sending messages that are not MCP", FALSE);
}

static void
handle_answer(
	AiMcpLink  *link,
	JsonObject *message
){
	JsonNode         *result = ai_json_get_node(message, "result");
	gint64            id = ai_json_get_int(message, "id", 0);
	g_autoptr(GError) error = NULL;
	Pending          *pending;

	pending = (Pending *)g_hash_table_lookup(link->pending, &id);
	if (pending == NULL)
	{
		/* The late answer to a request we gave up on is not a fault. */
		g_debug("MCP server '%s': an answer to nothing", link->config->name);
		if (id <= 0 || id > link->next_id)
			link_bad_message(link);
		return;
	}

	if (json_object_has_member(message, "error"))
	{
		JsonObject       *object = ai_json_get_object(message, "error");
		g_autofree gchar *text = ai_mcp_bounded_text(
			ai_json_get_string(object, "message", "the server reported an error"), 4096);

		error = g_error_new(AI_ERROR, AI_ERROR_TOOL_ERROR, "MCP server '%s': %s", link->config->name, text);
		pending_finish(pending, NULL, error);
		return;
	}
	if (result == NULL)
	{
		error = g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                    "MCP server '%s' sent an answer without a result", link->config->name);
		pending_finish(pending, NULL, error);
		return;
	}
	pending_finish(pending, result, NULL);
}

static void
handle_message(
	AiMcpLink *link,
	JsonNode  *node
){
	JsonObject  *message;
	const gchar *method;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		link_bad_message(link);
		return;
	}

	message = json_node_get_object(node);
	method = ai_json_get_string(message, "method", NULL);
	if (method != NULL)
	{
		if (ai_json_get_node(message, "id") != NULL)
			handle_server_request(link, message, method);
		else
			handle_notification(link, method);
	}
	else if (json_object_has_member(message, "id"))
	{
		handle_answer(link, message);
	}
	else
	{
		link_bad_message(link);
	}
}

static void
on_message(
	McpTransport *transport,
	JsonNode     *node,
	gpointer      data
){
	AiMcpLink *link = (AiMcpLink *)data;

	if (link->transport != transport)
		return;

	ai_mcp_link_ref(link);
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
	{
		/* A batch, which 2025-03-26 still had. */
		JsonArray *array = json_node_get_array(node);
		guint      i;

		for (i = 0; i < json_array_get_length(array) && link->transport == transport; i++)
			handle_message(link, json_array_get_element(array, i));
	}
	else
	{
		handle_message(link, node);
	}
	ai_mcp_link_unref(link);
}

static void
on_transport_error(
	McpTransport *transport,
	GError       *error,
	gpointer      data
){
	AiMcpLink *link = (AiMcpLink *)data;

	/* Either a line that did not parse, which costs itself, or the
	 * reason for the state change that follows. */
	g_debug("MCP server '%s': %s", link->config->name, error->message);
	if (link->transport != transport)
		return;
	if (!g_error_matches(error, MCP_ERROR, MCP_ERROR_PARSE_ERROR))
	{
		g_free(link->last_error);
		link->last_error = g_strdup(error->message);
	}
	else
	{
		ai_mcp_link_ref(link);
		link_bad_message(link);
		ai_mcp_link_unref(link);
	}
}

static void
on_transport_state(
	McpTransport *transport,
	gint          old_state,
	gint          new_state,
	gpointer      data
){
	AiMcpLink *link = (AiMcpLink *)data;

	(void)old_state;

	if (link->transport != transport)
		return;
	if (new_state != MCP_TRANSPORT_STATE_DISCONNECTED && new_state != MCP_TRANSPORT_STATE_ERROR)
		return;

	ai_mcp_link_ref(link);
	if (new_state == MCP_TRANSPORT_STATE_ERROR)
	{
		g_autofree gchar *reason = (gchar *)g_steal_pointer(&link->last_error);

		link_fail(link, reason != NULL ? reason : "the connection failed", TRUE);
	}
	else
		link_fail(link, "it closed the connection", TRUE);
	ai_mcp_link_unref(link);
}

/* ------------------------------------------------------------------
 * The process
 * ------------------------------------------------------------------ */

/*
 * Between fork and exec: async-signal-safe calls only.  The death signal
 * is a net under the orderly stop: were this program to crash, the server
 * would otherwise be left behind.  It is tied to the spawning *thread*,
 * which is the I/O thread and lives until every server has been stopped.
 */
static void
child_setup(gpointer data)
{
	ai_subprocess_child_setup_own_group(data);
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
}

typedef struct
{
	AiMcpLink    *link;
	GCancellable *run;
	gchar         buffer[4096];
} StderrRead;

static void
stderr_read_free(StderrRead *read)
{
	g_object_unref(read->run);
	ai_mcp_link_unref(read->link);
	g_free(read);
}

static void
on_stderr(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	StderrRead *read = (StderrRead *)data;
	gssize      got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);

	/* Read to the end even though only the tail is kept: a server whose
	 * stderr nobody empties stops when the pipe is full. */
	if (got <= 0 || g_cancellable_is_cancelled(read->run))
	{
		stderr_read_free(read);
		return;
	}
	ai_subprocess_tail_append(read->link->stderr_tail, read->buffer, (gsize)got, AI_SUBPROCESS_STDERR_TAIL_MAX);
	g_input_stream_read_async(G_INPUT_STREAM(source), read->buffer, sizeof read->buffer,
	                          G_PRIORITY_DEFAULT, read->run, on_stderr, read);
}

static McpTransport *
link_spawn(
	AiMcpLink  *link,
	GError    **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	StderrRead        *read;
	McpStdioTransport *transport;
	const gchar       *identifier;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_environ(launcher, link->config->env);
	/* GLib writes debug lines to stdout, which is the protocol here. */
	g_subprocess_launcher_unsetenv(launcher, "G_MESSAGES_DEBUG");
	if (link->config->cwd != NULL)
		g_subprocess_launcher_set_cwd(launcher, link->config->cwd);
	g_subprocess_launcher_set_child_setup(launcher, child_setup, NULL, NULL);

	link->process = g_subprocess_launcher_spawnv(launcher, (const gchar * const *)link->config->argv, error);
	if (link->process == NULL)
		return NULL;

	/* setpgid() ran before the exec this spawn waited for. */
	identifier = g_subprocess_get_identifier(link->process);
	if (identifier != NULL)
		ai_subprocess_set_origin(link->process, (pid_t)g_ascii_strtoll(identifier, NULL, 10), -1);

	g_string_truncate(link->stderr_tail, 0);
	read = g_new0(StderrRead, 1);
	read->link = ai_mcp_link_ref(link);
	read->run = g_object_ref(link->run);
	g_input_stream_read_async(g_subprocess_get_stderr_pipe(link->process), read->buffer, sizeof read->buffer,
	                          G_PRIORITY_DEFAULT, read->run, on_stderr, read);

	transport = mcp_stdio_transport_new_with_streams(g_subprocess_get_stdout_pipe(link->process),
	                                                 g_subprocess_get_stdin_pipe(link->process));
	mcp_stdio_transport_set_max_line_bytes(transport, LINK_MAX_MESSAGE);

	return MCP_TRANSPORT(transport);
}

/*
 * One process on its way out.  stdin is closed already, which is how a
 * well-behaved server is told; then the tree gets SIGTERM and SIGKILL
 * from ai_subprocess_kill_tree(), and @task -- if anybody waits -- is
 * answered once nothing of it is left.
 */
typedef struct
{
	AiMcpIo     *io;
	GSubprocess *process;
	GTask       *task;
	GSource     *timer;
	gint64       deadline;
} Reaper;

static void
reaper_done(Reaper *reaper)
{
	clear_source(&reaper->timer);
	if (reaper->task != NULL)
	{
		g_task_return_boolean(reaper->task, TRUE);
		g_object_unref(reaper->task);
	}
	g_object_unref(reaper->process);
	if (--reaper->io->reapers == 0 && reaper->io->quitting)
		g_main_loop_quit(reaper->io->loop);
	ai_mcp_io_unref(reaper->io);
	g_free(reaper);
}

static gboolean
on_reaper_poll(gpointer data)
{
	Reaper *reaper = (Reaper *)data;

	if (ai_subprocess_tree_alive(reaper->process) && g_get_monotonic_time() < reaper->deadline)
		return G_SOURCE_CONTINUE;
	reaper_done(reaper);
	return G_SOURCE_REMOVE;
}

static gboolean
on_reaper_grace(gpointer data)
{
	Reaper *reaper = (Reaper *)data;

	clear_source(&reaper->timer);
	ai_subprocess_kill_tree(reaper->process, LINK_KILL_GRACE_MS);
	return G_SOURCE_REMOVE;
}

static void
on_reaper_exit(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Reaper *reaper = (Reaper *)data;

	g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	clear_source(&reaper->timer);

	/* It may have left jobs in its group. */
	ai_subprocess_kill_tree(reaper->process, LINK_KILL_GRACE_MS);
	if (!ai_subprocess_tree_alive(reaper->process))
	{
		reaper_done(reaper);
		return;
	}
	reaper->deadline = g_get_monotonic_time() + (LINK_KILL_GRACE_MS + 1000) * (gint64)1000;
	reaper->timer = g_timeout_source_new(20);
	g_source_set_callback(reaper->timer, on_reaper_poll, reaper, NULL);
	g_source_attach(reaper->timer, reaper->io->context);
}

/* Takes @process and @task. */
static void
reap(
	AiMcpLink   *link,
	GSubprocess *process,
	gboolean     now,
	GTask       *task
){
	Reaper *reaper = g_new0(Reaper, 1);

	reaper->io = ai_mcp_io_ref(link->io);
	reaper->io->reapers++;
	reaper->process = process;
	reaper->task = task;
	if (now)
		ai_subprocess_kill_tree(process, LINK_KILL_GRACE_MS);
	else
		reaper->timer = link_timer(link, LINK_STOP_GRACE_MS, on_reaper_grace, reaper);
	g_subprocess_wait_async(process, NULL, on_reaper_exit, reaper);
}

/* ------------------------------------------------------------------
 * A run, from start to end
 * ------------------------------------------------------------------ */

static void
on_disconnected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	(void)data;

	mcp_transport_disconnect_finish(MCP_TRANSPORT(source), result, NULL);
}

/*
 * Ends the current run: nothing of it calls back afterwards.  Returns
 * the process, for the caller to reap.
 */
static GSubprocess *
link_teardown(AiMcpLink *link)
{
	g_autoptr(McpTransport) transport = (McpTransport *)g_steal_pointer(&link->transport);

	clear_source(&link->start_timer);
	clear_source(&link->retry_timer);
	clear_source(&link->relist_timer);
	link->relist = 0;
	link->bad_messages = 0;
	g_clear_pointer(&link->last_error, g_free);

	if (link->run != NULL)
		g_cancellable_cancel(link->run);
	g_clear_object(&link->run);

	if (transport != NULL)
	{
		guint i;

		for (i = 0; i < G_N_ELEMENTS(link->handlers); i++)
			g_signal_handler_disconnect(transport, link->handlers[i]);
		mcp_transport_disconnect_async(transport, NULL, on_disconnected, NULL);
	}

	return (GSubprocess *)g_steal_pointer(&link->process);
}

/* Everyone who waits for this server is told why it will not answer. */
static void
link_answer_all(
	AiMcpLink    *link,
	const GError *error
){
	GHashTableIter iter;
	gpointer       value;
	guint          i;

	for (i = 0; i < link->starting->len; i++)
	{
		GTask *task = G_TASK(g_ptr_array_index(link->starting, i));

		g_task_return_error(task, g_error_copy(error));
		g_object_unref(task);
	}
	g_ptr_array_set_size(link->starting, 0);

	/* A reply may start another request, so the table is looked at anew
	 * each time; with the transport gone such a request is refused. */
	for (;;)
	{
		g_hash_table_iter_init(&iter, link->pending);
		if (!g_hash_table_iter_next(&iter, NULL, &value))
			break;
		pending_finish((Pending *)value, NULL, error);
	}
	while (!g_queue_is_empty(&link->waiting))
		pending_finish((Pending *)g_queue_peek_head(&link->waiting), NULL, error);
}

static gboolean
on_retry(gpointer data)
{
	AiMcpLink *link = (AiMcpLink *)data;

	clear_source(&link->retry_timer);
	link_start(link);
	return G_SOURCE_REMOVE;
}

/*
 * What is still in the pipe.  A server prints its reason and exits, and
 * the end of its stdout is often seen before that last read came back.
 */
static void
link_drain_stderr(
	AiMcpLink   *link,
	GSubprocess *process
){
	GInputStream *stream = g_subprocess_get_stderr_pipe(process);
	guint         chunks;

	if (stream == NULL || !G_IS_POLLABLE_INPUT_STREAM(stream))
		return;
	for (chunks = 0; chunks < 64; chunks++)
	{
		gchar  buffer[1024];
		gssize got = g_pollable_input_stream_read_nonblocking(
			G_POLLABLE_INPUT_STREAM(stream), buffer, sizeof buffer, NULL, NULL);

		if (got <= 0)
			return;
		ai_subprocess_tail_append(link->stderr_tail, buffer, (gsize)got, AI_SUBPROCESS_STDERR_TAIL_MAX);
	}
}

/*
 * The run is over and it was not our idea.  @message says what went
 * wrong, as the rest of a sentence about the server.
 */
static void
link_fail(
	AiMcpLink   *link,
	const gchar *message,
	gboolean     retry
){
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError)      error = NULL;
	g_autofree gchar      *shown = NULL;
	g_autofree gchar      *said = NULL;
	gboolean               stable;

	if (link->closed)
		return;

	stable = link->ready_since != 0 && g_get_monotonic_time() - link->ready_since > LINK_STABLE_US;
	link->ready_since = 0;

	process = link_teardown(link);
	if (process != NULL)
	{
		link_drain_stderr(link, process);
		said = ai_subprocess_utf8_tail(link->stderr_tail->str, (gssize)link->stderr_tail->len, LINK_MAX_ERROR);
		if (said != NULL)
			g_strstrip(said);
		reap(link, (GSubprocess *)g_steal_pointer(&process), TRUE, NULL);
	}

	if (stable)
		link->failures = 0;
	link->failures++;

	/* What it printed is for the person; the model gets only ours. */
	shown = said != NULL && *said != '\0' ? g_strdup_printf("%s\n%s", message, said) : g_strdup(message);
	error = g_error_new(AI_ERROR, AI_ERROR_SERVICE_UNAVAILABLE,
	                    "MCP server '%s' failed: %s", link->config->name, message);

	link_set_state(link, AI_MCP_SERVER_FAILED, shown);
	link_answer_all(link, error);

	if (retry && link->failures <= LINK_MAX_RETRIES)
		link->retry_timer = link_timer(link, 1000u << (link->failures - 1), on_retry, link);
}

static gboolean
on_start_timeout(gpointer data)
{
	AiMcpLink        *link = (AiMcpLink *)data;
	g_autofree gchar *message = g_strdup_printf("it was not ready after %u seconds",
		MAX(link->config->start_timeout_ms / 1000, 1));

	link_fail(link, message, TRUE);
	return G_SOURCE_REMOVE;
}

static gboolean
version_known(const gchar *version)
{
	static const gchar * const known[] = {
		MCP_PROTOCOL_VERSION, "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05", NULL
	};

	return version != NULL && g_strv_contains(known, version);
}

static void
on_initialized(
	AiMcpLink    *link,
	JsonNode     *result,
	const GError *error,
	gpointer      data
){
	JsonObject    *object = result != NULL && JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
	JsonObject    *capabilities = ai_json_get_object(object, "capabilities");
	JsonObject    *info = ai_json_get_object(object, "serverInfo");
	const gchar   *version = ai_json_get_string(object, "protocolVersion", NULL);
	AiMcpSnapshot *snapshot;

	(void)data;

	/* Answered because the run is already being torn down. */
	if (link->transport == NULL)
		return;

	if (!version_known(version))
	{
		g_autofree gchar *name = version != NULL ? ai_mcp_bounded_text(version, 64) : NULL;
		g_autofree gchar *message = NULL;

		if (error != NULL)
			message = g_strdup_printf("it refused to start a session: %s", error->message);
		else
			message = g_strdup_printf("it speaks protocol version %s, which this client does not",
			                          name != NULL ? name : "(none)");
		/* Asking for a login again does not help, nor does a version. */
		link_fail(link, message,
		          error != NULL && !g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_API_KEY) &&
		          !g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_REQUEST));
		return;
	}

	link->has_tools = ai_json_get_object(capabilities, "tools") != NULL;
	link->has_prompts = ai_json_get_object(capabilities, "prompts") != NULL;
	link->has_resources = ai_json_get_object(capabilities, "resources") != NULL;

	snapshot = snapshot_edit(link);
	g_free(snapshot->instructions);
	g_free(snapshot->server_name);
	g_free(snapshot->server_version);
	snapshot->instructions = bounded_member(object, "instructions", LINK_MAX_INSTRUCTION);
	snapshot->server_name = bounded_member(info, "name", 128);
	snapshot->server_version = bounded_member(info, "version", 64);
	snapshot_publish(link, snapshot);

	link_notify(link, "notifications/initialized", NULL);
	if (AI_IS_MCP_HTTP(link->transport))
		ai_mcp_http_ready(AI_MCP_HTTP(link->transport), version);

	if (link->has_tools)
	{
		link_list(link, LIST_TOOLS);
	}
	else
	{
		snapshot = snapshot_edit(link);
		g_clear_pointer(&snapshot->tools, g_ptr_array_unref);
		snapshot->tools = g_ptr_array_new_with_free_func(tool_info_free);
		snapshot_publish(link, snapshot);
		link_ready(link);
	}
}

static void
link_initialize(AiMcpLink *link)
{
	JsonObject *params = json_object_new();
	JsonObject *capabilities = json_object_new();
	JsonObject *client = json_object_new();

	json_object_set_string_member(params, "protocolVersion", MCP_PROTOCOL_VERSION);
	if (link->config->root_dir != NULL)
		json_object_set_object_member(capabilities, "roots", json_object_new());
	if (link->config->apps)
	{
		JsonObject *extensions = json_object_new();
		JsonObject *ui = json_object_new();
		JsonArray  *types = json_array_new();

		json_array_add_string_element(types, AI_MCP_APP_MIME_TYPE);
		json_object_set_array_member(ui, "mimeTypes", types);
		json_object_set_object_member(extensions, "io.modelcontextprotocol/ui", ui);
		json_object_set_object_member(capabilities, "extensions", extensions);
	}
	json_object_set_object_member(params, "capabilities", capabilities);
	json_object_set_string_member(client, "name", "ai-glib");
	json_object_set_string_member(client, "version", AI_GLIB_PACKAGE_VERSION);
	json_object_set_object_member(params, "clientInfo", client);

	/* The start timer bounds it; this only has to be no shorter. */
	link_request(link, "initialize", params, link->config->start_timeout_ms + 1000,
	             on_initialized, NULL, NULL);
}

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	AiMcpLink        *link = (AiMcpLink *)data;
	g_autoptr(GError) error = NULL;
	gboolean          connected = mcp_transport_connect_finish(MCP_TRANSPORT(source), result, &error);

	if (link->transport == MCP_TRANSPORT(source))
	{
		if (connected)
			link_initialize(link);
		else
			link_fail(link, error->message, !g_error_matches(error, AI_ERROR, AI_ERROR_INVALID_API_KEY));
	}
	ai_mcp_link_unref(link);
}

static void
link_start(AiMcpLink *link)
{
	g_autoptr(GError) error = NULL;
	McpTransport     *transport;

	if (link->closed || link->transport != NULL)
		return;

	clear_source(&link->retry_timer);
	link->run = g_cancellable_new();
	link_set_state(link, AI_MCP_SERVER_STARTING, NULL);

	if (link->config->url != NULL)
		transport = MCP_TRANSPORT(ai_mcp_http_new(link->config->url, (const gchar * const *)link->config->headers,
		                                          link->config->legacy_sse, LINK_MAX_MESSAGE));
	else
		transport = link_spawn(link, &error);

	if (transport == NULL)
	{
		/* No such program now means no such program in a second. */
		link_fail(link, error->message, FALSE);
		return;
	}

	link->transport = transport;
	link->handlers[0] = g_signal_connect(transport, "message-received", G_CALLBACK(on_message), link);
	link->handlers[1] = g_signal_connect(transport, "state-changed", G_CALLBACK(on_transport_state), link);
	link->handlers[2] = g_signal_connect(transport, "error", G_CALLBACK(on_transport_error), link);
	link->start_timer = link_timer(link, MAX(link->config->start_timeout_ms, 1), on_start_timeout, link);
	mcp_transport_connect_async(transport, NULL, on_connected, ai_mcp_link_ref(link));
}

/* ------------------------------------------------------------------
 * From other threads
 * ------------------------------------------------------------------ */

/* A GTask without a source object, with the link as its task data. */
static GTask *
link_task(
	AiMcpLink           *link,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(NULL, cancellable, callback, user_data);

	g_task_set_task_data(task, ai_mcp_link_ref(link), (GDestroyNotify)ai_mcp_link_unref);
	return task;
}

static void
task_return_stopped(GTask *task)
{
	g_task_return_new_error(task, AI_ERROR, AI_ERROR_CANCELLED, "the MCP server has been stopped");
	g_object_unref(task);
}

static gboolean
start_on_io(gpointer data)
{
	GTask     *task = G_TASK(data);
	AiMcpLink *link = (AiMcpLink *)g_task_get_task_data(task);

	if (link->closed)
	{
		task_return_stopped(task);
		return G_SOURCE_REMOVE;
	}
	if (link->snapshot->state == AI_MCP_SERVER_READY)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return G_SOURCE_REMOVE;
	}

	g_ptr_array_add(link->starting, task);
	link_start(link);
	return G_SOURCE_REMOVE;
}

void
ai_mcp_link_start_async(
	AiMcpLink           *link,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = link_task(link, cancellable, callback, user_data);

	if (!ai_mcp_io_post(link->io, start_on_io, task))
		task_return_stopped(task);
}

gboolean
ai_mcp_link_start_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_boolean(G_TASK(result), error);
}

static gboolean
stop_on_io(gpointer data)
{
	GTask       *task = G_TASK(data);
	AiMcpLink   *link = (AiMcpLink *)g_task_get_task_data(task);
	GSubprocess *process;

	if (!link->closed)
	{
		g_autoptr(GError) error = g_error_new(AI_ERROR, AI_ERROR_CANCELLED,
			"MCP server '%s' has been stopped", link->config->name);

		link->closed = TRUE;
		process = link_teardown(link);
		link_set_state(link, AI_MCP_SERVER_STOPPED, NULL);
		link_answer_all(link, error);
		if (process != NULL)
		{
			reap(link, process, FALSE, task);
			return G_SOURCE_REMOVE;
		}
	}

	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

void
ai_mcp_link_stop_async(
	AiMcpLink           *link,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = link_task(link, NULL, callback, user_data);

	if (!ai_mcp_io_post(link->io, stop_on_io, task))
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
	}
}

gboolean
ai_mcp_link_stop_finish(GAsyncResult *result)
{
	return g_task_propagate_boolean(G_TASK(result), NULL);
}

static gboolean
restart_on_io(gpointer data)
{
	AiMcpLink *link = (AiMcpLink *)data;

	if (!link->closed)
	{
		GSubprocess      *process = link_teardown(link);
		g_autoptr(GError) error = g_error_new(AI_ERROR, AI_ERROR_CANCELLED,
			"MCP server '%s' is being restarted", link->config->name);

		if (process != NULL)
			reap(link, process, FALSE, NULL);
		link->failures = 0;
		link->ready_since = 0;
		link_answer_all(link, error);
		link_start(link);
	}
	ai_mcp_link_unref(link);
	return G_SOURCE_REMOVE;
}

void
ai_mcp_link_restart(AiMcpLink *link)
{
	if (!ai_mcp_io_post(link->io, restart_on_io, ai_mcp_link_ref(link)))
		ai_mcp_link_unref(link);
}

/* One call from outside. */
typedef struct
{
	AiMcpLink      *link;
	GTask          *task;
	gchar          *method;
	gchar          *params;
	guint           timeout_ms;
	AiMcpConvert    convert;
	gpointer        convert_data;
	GDestroyNotify  convert_free;
	GDestroyNotify  result_free;
} Call;

static void
call_free(gpointer data)
{
	Call *call = (Call *)data;

	if (call->convert_free != NULL)
		call->convert_free(call->convert_data);
	g_free(call->method);
	g_free(call->params);
	g_object_unref(call->task);
	ai_mcp_link_unref(call->link);
	g_free(call);
}

static void
on_call_reply(
	AiMcpLink    *link,
	JsonNode     *result,
	const GError *error,
	gpointer      data
){
	Call     *call = (Call *)data;
	GError   *failure = NULL;
	gpointer  value;

	(void)link;

	if (error != NULL)
	{
		g_task_return_error(call->task, g_error_copy(error));
		return;
	}
	value = call->convert(result, call->convert_data, &failure);
	if (value == NULL)
		g_task_return_error(call->task, failure);
	else
		g_task_return_pointer(call->task, value, call->result_free);
}

static gboolean
call_on_io(gpointer data)
{
	Call         *call = (Call *)data;
	AiMcpLink    *link = call->link;
	GCancellable *cancellable = g_task_get_cancellable(call->task);
	JsonNode     *params = NULL;
	Pending      *pending;

	if (link->closed || g_cancellable_is_cancelled(cancellable))
	{
		g_task_return_new_error(call->task, AI_ERROR, AI_ERROR_CANCELLED,
		                        link->closed ? "the MCP server has been stopped" : "the call was cancelled");
		call_free(call);
		return G_SOURCE_REMOVE;
	}

	if (call->params != NULL)
		params = json_from_string(call->params, NULL);

	pending = pending_new(link, call->method, params, call->timeout_ms, on_call_reply, call, call_free);
	if (cancellable != NULL)
	{
		pending->cancel = g_cancellable_source_new(cancellable);
		g_source_set_callback(pending->cancel, G_SOURCE_FUNC(on_pending_cancelled), pending, NULL);
		g_source_attach(pending->cancel, link->io->context);
	}

	if (link->snapshot->state == AI_MCP_SERVER_READY)
	{
		pending_send(pending);
		return G_SOURCE_REMOVE;
	}

	/*
	 * Not running: the call is what brings it back, but no sooner than
	 * the backoff allows -- a server that dies on every call would
	 * otherwise be respawned as fast as a model can ask.
	 */
	g_queue_push_tail(&link->waiting, pending);
	pending->timer = link_timer(link, link->config->start_timeout_ms + 1000, on_pending_timeout, pending);
	if (link->retry_timer == NULL)
		link_start(link);
	return G_SOURCE_REMOVE;
}

void
ai_mcp_link_request_async(
	AiMcpLink           *link,
	const gchar         *method,
	const gchar         *params,
	guint                timeout_ms,
	AiMcpConvert         convert,
	gpointer             convert_data,
	GDestroyNotify       convert_free,
	GDestroyNotify       result_free,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Call *call = g_new0(Call, 1);

	call->link = ai_mcp_link_ref(link);
	call->task = g_task_new(NULL, cancellable, callback, user_data);
	/* The reply says "cancelled" itself, in the library's own domain. */
	g_task_set_check_cancellable(call->task, FALSE);
	call->method = g_strdup(method);
	call->params = g_strdup(params);
	call->timeout_ms = timeout_ms;
	call->convert = convert;
	call->convert_data = convert_data;
	call->convert_free = convert_free;
	call->result_free = result_free;

	if (!ai_mcp_io_post(link->io, call_on_io, call))
	{
		g_task_return_new_error(call->task, AI_ERROR, AI_ERROR_CANCELLED, "the MCP server has been stopped");
		call_free(call);
	}
}

gpointer
ai_mcp_link_request_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}
