/*
 * provider-contract.h - What every provider class promises
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One table of scenarios, run against every provider class.  A provider
 * is a row of ContractProvider: how its peer says each thing ("Hello",
 * a tool call, an error), and for each scenario it does not meet, why.
 *
 *   CONTRACT_MEETS   the default: the scenario is run and must pass
 *   CONTRACT_NOT     its protocol has no such thing, or the library
 *                    documents that it does not report it; not run
 *   CONTRACT_DEFECT  it should and does not.  The scenario is run in a
 *                    child, where it has to fail; once it passes, the
 *                    test fails until the row is taken out of the table
 *
 * A CLI's peer is tests/replay/contract-peer.bash and its words are peer
 * actions; an HTTP provider's is a socket in this process and its words
 * are body text.  Both are written with ' for ", as in the other fakes.
 *
 * tests/test-provider-contract.c holds the CLI providers and
 * tests/test-provider-contract-http.c the HTTP ones, so that the two run
 * side by side.
 */

#pragma once

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include "ai-glib.h"
#include "core/ai-property-util.h"

typedef enum
{
	CONTRACT_ANSWER,
	CONTRACT_START_FIRST,
	CONTRACT_SAME_TEXT,
	CONTRACT_TOOL,
	CONTRACT_PARALLEL_TOOLS,
	CONTRACT_THINKING,
	CONTRACT_USAGE,
	CONTRACT_ERROR_EXIT_0,
	CONTRACT_AUTH,
	CONTRACT_RATE_LIMIT,
	CONTRACT_SESSION_LIMIT,
	CONTRACT_CANCEL_BEFORE,
	CONTRACT_CANCEL_DURING,
	CONTRACT_DEATH,
	CONTRACT_CUT_LINE,
	CONTRACT_NO_NEWLINE,
	CONTRACT_TWO_TURNS,
	CONTRACT_UNKNOWN_EVENT,
	CONTRACT_DEADLINE,
	CONTRACT_DISPOSE,
	CONTRACT_HEARTBEAT,
	CONTRACT_APPROVAL,
	CONTRACT_N_SCENARIOS
} ContractScenario;

static const gchar *const contract_names[CONTRACT_N_SCENARIOS] = {
	"answer", "start-first", "same-text", "tool", "parallel-tools", "thinking",
	"usage", "error-exit-0", "auth", "rate-limit", "session-limit",
	"cancel-before", "cancel-during", "death", "cut-line", "no-newline",
	"two-turns", "unknown-event", "deadline", "dispose", "heartbeat", "approval"
};

typedef enum { CONTRACT_MEETS, CONTRACT_NOT, CONTRACT_DEFECT } ContractVerdict;

typedef struct
{
	ContractVerdict  verdict;
	const gchar     *why;
} ContractRow;

typedef struct
{
	const gchar *label;         /* in the test's path */
	const gchar *provider;      /* for ai_provider_factory_new_from_string() */
	const gchar *setting;       /* NULL, or one NAME=VALUE */

	/* One turn is open, then what it says, then close. */
	const gchar *open;
	const gchar *text;          /* says "Hello" */
	const gchar *thinking;      /* thinks "Hmm" */
	const gchar *ids[2];        /* of the two calls; NULL: "t1" and "t2" */
	const gchar *tool;          /* makes the first, a shell, with "ls" */
	const gchar *tool_done;
	const gchar *tool2;         /* makes the second before that is done */
	const gchar *tool2_done;
	const gchar *unknown;       /* something from a later version */
	const gchar *close;         /* 5 tokens in, 7 out */

	/* Whole peers.  For HTTP: "STATUS body". */
	const gchar *chat;          /* "Hello" in one piece; NULL: as streamed */
	const gchar *error;         /* reports a failure and exits 0 */
	const gchar *auth;
	const gchar *rate_limit;
	const gchar *session_limit;

	gboolean     http;
	ContractRow  rows[CONTRACT_N_SCENARIOS];
} ContractProvider;

/*
 * How a provider asks a person in the middle of a turn.  One with no row
 * here has to say by itself that it cannot, and why.
 */
typedef struct
{
	const gchar *label;
	const gchar *open;       /* NULL: as the provider's */
	const gchar *ask;        /* asks to run "ls" in a shell */
	const gchar *allowed;    /* in the answer to it, when allowed */
	const gchar *denied;
	const gchar *cancelled;  /* closed without an answer */
} ContractAsk;

/* Set by a main() whose providers can ask, before contract_main(). */
static const ContractAsk *contract_asks = NULL;
static guint contract_n_asks = 0;

typedef struct
{
	const ContractProvider *provider;
	ContractScenario        scenario;
} ContractCase;

/* ------------------------------------------------------------------ */
/* The HTTP peer                                                       */
/* ------------------------------------------------------------------ */

/* Answers every connection with the same bytes, then closes or hangs. */
typedef struct
{
	GSocket *listener;
	GThread *thread;
	GMutex   lock;
	gchar   *reply;        /* under lock: the response after the headers */
	gchar   *type;
	guint    status;
	guint    stall_ms;
	gboolean hang;         /* keep the connection open after the body */
	gint     requests;     /* atomic */
	gint     hung_up;      /* atomic: clients that left a hung connection */
	gint     stop;         /* atomic */
	guint16  port;
} ContractServer;

/* Reads one request: its headers, and as much body as they announce. */
static gboolean
contract_server_read(GSocket *socket)
{
	g_autoptr(GString) got = g_string_new(NULL);

	for (;;)
	{
		gchar buffer[4096];
		gssize n = g_socket_receive(socket, buffer, sizeof buffer, NULL, NULL);
		const gchar *end;
		const gchar *length;
		g_autofree gchar *head = NULL;

		if (n <= 0)
			return FALSE;
		g_string_append_len(got, buffer, n);
		end = strstr(got->str, "\r\n\r\n");
		if (end == NULL)
			continue;
		head = g_ascii_strdown(got->str, end - got->str);
		length = strstr(head, "content-length:");
		if (length == NULL ||
		    (gint64)(got->len - (gsize)(end + 4 - got->str)) >=
		    g_ascii_strtoll(length + strlen("content-length:"), NULL, 10))
			return TRUE;
	}
}

static void
contract_server_answer(ContractServer *self, GSocket *socket)
{
	g_autoptr(GString) out = NULL;
	gboolean hang;
	guint stall;
	gsize sent = 0;

	if (!contract_server_read(socket))
		return;

	g_mutex_lock(&self->lock);
	out = g_string_new(NULL);
	g_string_printf(out, "HTTP/1.1 %u X\r\nContent-Type: %s\r\nConnection: close\r\n\r\n%s",
	                self->status, self->type, self->reply);
	hang = self->hang;
	stall = self->stall_ms;
	g_mutex_unlock(&self->lock);
	g_atomic_int_inc(&self->requests);

	if (stall > 0)
		g_usleep(stall * 1000);
	while (sent < out->len)
	{
		gssize n = g_socket_send(socket, out->str + sent, out->len - sent, NULL, NULL);

		if (n <= 0)
			return;
		sent += (gsize)n;
	}

	while (hang && !g_atomic_int_get(&self->stop))
	{
		gchar byte;

		g_socket_set_timeout(socket, 1);
		if (g_socket_receive(socket, &byte, 1, NULL, NULL) == 0)
		{
			g_atomic_int_inc(&self->hung_up);
			return;
		}
	}
}

static gpointer
contract_server_thread(gpointer data)
{
	ContractServer *self = data;

	while (!g_atomic_int_get(&self->stop))
	{
		g_autoptr(GSocket) socket = g_socket_accept(self->listener, NULL, NULL);

		if (socket == NULL)
			continue;
		contract_server_answer(self, socket);
		g_socket_close(socket, NULL);
	}

	return NULL;
}

static ContractServer *
contract_server_new(void)
{
	ContractServer *self = g_new0(ContractServer, 1);
	g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autoptr(GSocketAddress) address = g_inet_socket_address_new(loopback, 0);
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) error = NULL;

	g_mutex_init(&self->lock);
	self->status = 200;
	self->reply = g_strdup("");
	self->type = g_strdup("text/event-stream");
	self->listener = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_bind(self->listener, address, TRUE, &error));
	g_assert_true(g_socket_listen(self->listener, &error));
	bound = g_socket_get_local_address(self->listener, &error);
	g_assert_no_error(error);
	self->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_socket_set_timeout(self->listener, 1);
	self->thread = g_thread_new("contract-peer", contract_server_thread, self);

	return self;
}

static void
contract_server_free(ContractServer *self)
{
	g_atomic_int_set(&self->stop, 1);
	g_socket_shutdown(self->listener, TRUE, TRUE, NULL);
	g_thread_join(self->thread);
	g_object_unref(self->listener);
	g_mutex_clear(&self->lock);
	g_free(self->reply);
	g_free(self->type);
	g_free(self);
}

/* ------------------------------------------------------------------ */
/* One case                                                            */
/* ------------------------------------------------------------------ */

typedef struct
{
	const ContractProvider *provider;
	gchar          *dir;
	GObject        *client;
	AiConfig       *config;
	ContractServer *server;
	GCancellable   *cancellable;

	/* The turn. */
	GPtrArray      *events;        /* AiEvent */
	guint           answers;       /* how often the callback ran */
	guint           late_events;   /* events after the callback */
	AiResponse     *response;
	GError         *error;
	AiEventKind     cancel_on;     /* or -1 */
	guint           beats;
} Contract;

static gboolean
on_contract_late(gpointer user_data)
{
	Contract *fx = user_data;

	g_error("%s: no answer in 20 s", fx->provider->label);
	return G_SOURCE_REMOVE;
}

static gboolean
on_contract_beat(gpointer user_data)
{
	((Contract *)user_data)->beats++;
	return G_SOURCE_CONTINUE;
}

static void
on_contract_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	Contract *fx = user_data;

	(void)source;
	if (fx->answers > 0)
		fx->late_events++;
	g_ptr_array_add(fx->events, ai_event_ref(event));
	if (ai_event_get_kind(event) == fx->cancel_on)
		g_cancellable_cancel(fx->cancellable);
}

static void
on_contract_streamed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Contract *fx = user_data;

	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	fx->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result,
	                                                &fx->error);
	fx->answers++;
}

static void
on_contract_chatted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Contract *fx = user_data;

	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	fx->response = ai_provider_chat_finish(AI_PROVIDER(source), result, &fx->error);
	fx->answers++;
}

/* ' to ", for the words of the table. */
static gchar *
contract_words(const gchar *first, ...)
{
	GString *out = g_string_new(NULL);
	const gchar *piece;
	va_list args;
	gchar *p;

	va_start(args, first);
	for (piece = first; piece != NULL; piece = va_arg(args, const gchar *))
		g_string_append(out, piece);
	va_end(args);
	for (p = out->str; *p != '\0'; p++)
		if (*p == '\'')
			*p = '"';

	return g_string_free(out, FALSE);
}

/* What the peer does from now on. */
static void
contract_set_peer(Contract *fx, const gchar *words)
{
	g_autofree gchar *path = NULL;

	if (fx->provider->http)
	{
		guint status = 200;
		const gchar *body = words;

		if (g_ascii_isdigit(words[0]))
		{
			status = (guint)g_ascii_strtoull(words, NULL, 10);
			body = words + 4;
		}
		g_mutex_lock(&fx->server->lock);
		g_free(fx->server->reply);
		fx->server->reply = g_strdup(body);
		fx->server->status = status;
		g_free(fx->server->type);
		fx->server->type = g_strdup(body[0] == '{' ? "application/json"
		                                           : "text/event-stream");
		g_mutex_unlock(&fx->server->lock);
		return;
	}

	path = g_build_filename(fx->dir, "script", NULL);
	g_assert_true(g_file_set_contents(path, words, -1, NULL));
}

/* The peer's whole stdout or body is @words..., NULL-terminated. */
#define contract_peer(fx, ...) \
	G_STMT_START { \
		g_autofree gchar *words_ = contract_words(__VA_ARGS__, NULL); \
		contract_set_peer((fx), words_); \
	} G_STMT_END

static void
contract_setup(Contract *fx, const ContractProvider *provider)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *peer = NULL;
	g_autofree gchar *script = NULL;
	gsize length = 0;

	memset(fx, 0, sizeof *fx);
	fx->provider = provider;
	fx->cancel_on = (AiEventKind)-1;
	fx->events = g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);
	fx->cancellable = g_cancellable_new();
	fx->config = ai_config_new();
	fx->dir = g_dir_make_tmp("ai-contract-XXXXXX", &error);
	g_assert_no_error(error);

	if (provider->http)
	{
		AiProviderType type = ai_provider_type_from_string(provider->provider);
		g_autofree gchar *url = NULL;

		fx->server = contract_server_new();
		url = g_strdup_printf("http://127.0.0.1:%u", fx->server->port);
		ai_config_set_api_key(fx->config, type, "not-a-key");
		ai_config_set_base_url(fx->config, type, url);
		ai_config_set_timeout(fx->config, 20);
		ai_config_set_max_retries(fx->config, 0);
	}

	fx->client = ai_provider_factory_new_from_string(provider->provider, fx->config,
	                                                 &error);
	g_assert_no_error(error);
	if (provider->setting != NULL)
	{
		g_assert_true(ai_property_set_from_assignment(fx->client, provider->setting,
		                                              &error));
		g_assert_no_error(error);
	}
	g_signal_connect(fx->client, "event", G_CALLBACK(on_contract_event), fx);
	if (provider->http)
		return;

	g_assert_true(g_file_get_contents("tests/replay/contract-peer.bash", &script,
	                                  &length, &error));
	peer = g_build_filename(fx->dir, "peer", NULL);
	g_assert_true(g_file_set_contents_full(peer, script, (gssize)length,
	                                       G_FILE_SET_CONTENTS_NONE, 0700, &error));
	if (AI_IS_ACP_CLIENT(fx->client))
	{
		const gchar *argv[] = { NULL, NULL };

		argv[0] = peer;
		ai_acp_client_set_argv(AI_ACP_CLIENT(fx->client), argv);
		ai_acp_client_set_shutdown_timeout_ms(AI_ACP_CLIENT(fx->client), 200);
	}
	else
		ai_cli_client_set_executable_path(AI_CLI_CLIENT(fx->client), peer);
	ai_cli_client_set_env(AI_CLI_CLIENT(fx->client), "PEER_DIR", fx->dir);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(fx->client), fx->dir);
	ai_cli_client_set_session_persistence(AI_CLI_CLIENT(fx->client), FALSE);
	ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(fx->client), 15000);
}

static void
contract_teardown(Contract *fx)
{
	static const gchar *const names[] = { "peer", "script", "pids", NULL };
	guint i;

	g_clear_object(&fx->client);
	g_clear_object(&fx->config);
	g_clear_object(&fx->cancellable);
	g_clear_object(&fx->response);
	g_clear_error(&fx->error);
	g_ptr_array_unref(fx->events);
	g_clear_pointer(&fx->server, contract_server_free);
	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

		g_unlink(path);
	}
	g_rmdir(fx->dir);
	g_free(fx->dir);
}

static void
contract_start(Contract *fx, gboolean stream)
{
	GList *messages = g_list_append(NULL, ai_message_new_user("hi"));

	g_ptr_array_set_size(fx->events, 0);
	fx->answers = 0;
	if (stream)
		ai_streamable_chat_stream_async(AI_STREAMABLE(fx->client), messages, NULL,
		                                100, NULL, fx->cancellable,
		                                on_contract_streamed, fx);
	else
		ai_provider_chat_async(AI_PROVIDER(fx->client), messages, NULL, 100, NULL,
		                       fx->cancellable, on_contract_chatted, fx);
	g_list_free_full(messages, g_object_unref);
}

static void
contract_wait(Contract *fx)
{
	guint late = g_timeout_add_seconds(20, on_contract_late, fx);

	while (fx->answers == 0)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(late);
}

/* Goes on for @ms after the answer, for what should not come any more. */
static void
contract_linger(Contract *fx, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
	guint beat = g_timeout_add(5, on_contract_beat, fx);

	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(beat);
}

static void
contract_turn(Contract *fx, gboolean stream)
{
	contract_start(fx, stream);
	contract_wait(fx);
}

/* ── What a turn said ─────────────────────────────────────────────── */

static guint
contract_count(Contract *fx, AiEventKind kind)
{
	guint n = 0;
	guint i;

	for (i = 0; i < fx->events->len; i++)
		n += ai_event_get_kind(g_ptr_array_index(fx->events, i)) == kind;

	return n;
}

/* The text of every event of @kind, joined. */
static gchar *
contract_joined(Contract *fx, AiEventKind kind)
{
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < fx->events->len; i++)
	{
		AiEvent *event = g_ptr_array_index(fx->events, i);

		if (ai_event_get_kind(event) == kind && ai_event_get_text(event) != NULL)
			g_string_append(out, ai_event_get_text(event));
	}

	return g_string_free(out, FALSE);
}

static void
contract_assert_hello(Contract *fx)
{
	g_autofree gchar *text = NULL;

	g_assert_no_error(fx->error);
	g_assert_nonnull(fx->response);
	g_assert_cmpuint(fx->answers, ==, 1);
	text = ai_response_get_text(fx->response);
	g_assert_cmpstr(text, ==, "Hello");
}

/* The call was made once, with its words, and answered after. */
static void
contract_assert_tool(Contract *fx, guint which)
{
	const gchar *const ids[] = { "t1", "t2" };
	const gchar *id = fx->provider->ids[which] != NULL ? fx->provider->ids[which]
	                                                   : ids[which];
	gint started = -1;
	gint finished = -1;
	gboolean words = FALSE;
	guint i;

	for (i = 0; i < fx->events->len; i++)
	{
		AiEvent *event = g_ptr_array_index(fx->events, i);
		const gchar *other = ai_event_get_tool_use_id(event);

		if (g_strcmp0(other, id) != 0)
			continue;
		if (ai_event_get_kind(event) == AI_EVENT_TOOL_STARTED)
		{
			AiToolUse *tool = ai_event_get_tool_use(event);
			g_autofree gchar *input = NULL;

			g_assert_nonnull(tool);
			g_assert_cmpstr(ai_tool_use_get_name(tool), !=, "");
			if (ai_tool_use_get_input(tool) != NULL)
				input = json_to_string(ai_tool_use_get_input(tool), FALSE);
			words |= input != NULL && strstr(input, "ls") != NULL;
			if (started < 0)
				started = (gint)i;
			/* A call may be said twice, never after its result. */
			g_assert_cmpint(finished, ==, -1);
		}
		else if (ai_event_get_kind(event) == AI_EVENT_TOOL_FINISHED)
		{
			g_assert_cmpint(finished, ==, -1);
			finished = (gint)i;
			g_assert_nonnull(ai_event_get_tool_result(event));
		}
	}
	g_assert_cmpint(started, >=, 0);
	g_assert_true(words);
	/* An HTTP provider asks for a tool; whoever drives it runs it. */
	if (!fx->provider->http)
		g_assert_cmpint(finished, >, started);
}

static void
contract_assert_cancelled(Contract *fx)
{
	g_assert_null(fx->response);
	g_assert_nonnull(fx->error);
	if (!g_error_matches(fx->error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_assert_error(fx->error, AI_ERROR, AI_ERROR_CANCELLED);
	g_assert_cmpuint(fx->answers, ==, 1);
}

/* Whether @pid is a process that still runs; a zombie is not. */
static gboolean
contract_runs(gint pid)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", pid);
	g_autofree gchar *stat = NULL;
	const gchar *state;

	if (!g_file_get_contents(path, &stat, NULL, NULL))
		return FALSE;
	state = strrchr(stat, ')');

	return state != NULL && strlen(state) > 2 && state[2] != 'Z';
}

/* Every process of the peer is gone, or the connection is. */
static void
contract_assert_nothing_left(Contract *fx)
{
	gint64 until = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
	g_autofree gchar *path = g_build_filename(fx->dir, "pids", NULL);
	g_autofree gchar *data = NULL;
	g_auto(GStrv) pids = NULL;
	guint i;

	if (fx->provider->http)
	{
		while (g_atomic_int_get(&fx->server->hung_up) == 0 &&
		       g_get_monotonic_time() < until)
			contract_linger(fx, 20);
		g_assert_cmpint(g_atomic_int_get(&fx->server->hung_up), ==, 1);
		return;
	}

	if (!g_file_get_contents(path, &data, NULL, NULL))
		return;
	pids = g_strsplit(data, "\n", -1);
	for (i = 0; pids[i] != NULL; i++)
	{
		gint pid = (gint)g_ascii_strtoll(pids[i], NULL, 10);

		if (pid <= 1)
			continue;
		while (contract_runs(pid) && g_get_monotonic_time() < until)
			contract_linger(fx, 20);
		if (contract_runs(pid))
		{
			g_autofree gchar *what = g_strdup_printf("/proc/%d/stat", pid);
			g_autofree gchar *stat = NULL;

			g_file_get_contents(what, &stat, NULL, NULL);
			g_error("%s: process %d was left running (%s), of %s",
			        fx->provider->label, pid, stat, data);
		}
	}
}

/* ── The scenarios ────────────────────────────────────────────────── */

static void
contract_fails_with(Contract *fx, const gchar *peer, gint code)
{
	g_assert_nonnull(peer);
	contract_peer(fx, peer);
	contract_turn(fx, TRUE);
	g_assert_null(fx->response);
	g_assert_error(fx->error, AI_ERROR, code);
	g_assert_cmpuint(fx->answers, ==, 1);
}

/* What a person does about a request: each in turn. */
typedef struct
{
	guint asked;
	guint how;     /* 0 allow, 1 deny, 2 close */
} ContractPerson;

typedef struct
{
	AiInteraction *interaction;
	guint          how;
} ContractAnswer;

static gboolean
on_contract_answer(gpointer data)
{
	ContractAnswer *answer = data;

	if (answer->how == 0)
		g_assert_true(ai_interaction_allow(answer->interaction,
			AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL));
	else if (answer->how == 1)
		g_assert_true(ai_interaction_deny(answer->interaction, NULL, NULL));
	else
		g_assert_true(ai_interaction_cancel(answer->interaction, NULL));
	g_object_unref(answer->interaction);
	g_free(answer);
	return G_SOURCE_REMOVE;
}

static gboolean
on_contract_ask(AiInteractive *client, AiInteraction *interaction, gpointer data)
{
	ContractPerson *person = data;
	ContractAnswer *answer = g_new0(ContractAnswer, 1);

	(void)client;
	person->asked++;
	g_assert_cmpint(ai_interaction_get_kind(interaction), ==, AI_INTERACTION_PERMISSION);
	g_assert_cmpstr(ai_interaction_get_command(interaction), ==, "ls");
	g_assert_cmpstr(ai_interaction_get_title(interaction), !=, "");
	answer->interaction = g_object_ref(interaction);
	answer->how = person->how;
	g_timeout_add(20, on_contract_answer, answer);
	return TRUE;
}

/* Asked, allowed, denied, closed: the engine hears each in its own words. */
static void
contract_approval(Contract *fx)
{
	const ContractProvider *p = fx->provider;
	const ContractAsk *ask = NULL;
	const gchar *heard[3];
	g_autofree gchar *path = NULL;
	ContractPerson person = { 0, 0 };
	guint i;

	for (i = 0; i < contract_n_asks; i++)
		if (g_str_equal(contract_asks[i].label, p->label))
			ask = &contract_asks[i];
	if (ask == NULL)
	{
		if (!p->http)
		{
			g_assert_false(ai_interactive_can_ask(AI_INTERACTIVE(fx->client),
				AI_INTERACTION_PERMISSION));
			g_assert_nonnull(ai_interactive_get_refusal(AI_INTERACTIVE(fx->client)));
		}
		g_test_skip(p->http ? "its tools run in AiConversation, which asks for them"
		            : ai_interactive_get_refusal(AI_INTERACTIVE(fx->client)));
		return;
	}

	heard[0] = ask->allowed;
	heard[1] = ask->denied;
	heard[2] = ask->cancelled;
	path = g_build_filename(fx->dir, "heard", NULL);
	g_assert_true(ai_interactive_can_ask(AI_INTERACTIVE(fx->client),
		AI_INTERACTION_PERMISSION));
	g_signal_connect(fx->client, "interaction", G_CALLBACK(on_contract_ask), &person);
	for (person.how = 0; person.how < G_N_ELEMENTS(heard); person.how++)
	{
		g_autofree gchar *said = NULL;
		g_autofree gchar *wanted = g_strdup(heard[person.how]);

		g_strdelimit(wanted, "'", '"');
		contract_peer(fx, ask->open != NULL ? ask->open : p->open, ask->ask,
		              "take\n", p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		g_assert_cmpuint(person.asked, ==, person.how + 1);
		g_assert_true(g_file_get_contents(path, &said, NULL, NULL));
		g_assert_nonnull(strstr(said, wanted));
		/* A no is never written as a yes. */
		if (person.how > 0)
		{
			g_autofree gchar *yes = g_strdup(heard[0]);

			g_strdelimit(yes, "'", '"');
			g_assert_null(strstr(said, yes));
		}
		g_unlink(path);
	}
}

static void
contract_run(Contract *fx, ContractScenario scenario)
{
	const ContractProvider *p = fx->provider;
	g_autofree gchar *text = NULL;
	guint i;

	switch (scenario)
	{
	case CONTRACT_ANSWER:
		contract_peer(fx, p->open, p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		g_assert_cmpint(ai_response_get_stop_reason(fx->response), ==,
		                AI_STOP_REASON_END_TURN);
		text = contract_joined(fx, AI_EVENT_TEXT_DELTA);
		g_assert_cmpstr(text, ==, "Hello");
		/* The end is said once, and nothing after it. */
		g_assert_cmpuint(contract_count(fx, AI_EVENT_STREAM_END), ==, 1);
		g_assert_cmpint(ai_event_get_kind(g_ptr_array_index(fx->events,
			fx->events->len - 1)), ==, AI_EVENT_STREAM_END);
		contract_linger(fx, 30);
		g_assert_cmpuint(fx->answers, ==, 1);
		g_assert_cmpuint(fx->late_events, ==, 0);
		break;

	case CONTRACT_START_FIRST:
		contract_peer(fx, p->open, p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		g_assert_cmpuint(contract_count(fx, AI_EVENT_STREAM_START), ==, 1);
		g_assert_cmpint(ai_event_get_kind(g_ptr_array_index(fx->events, 0)), ==,
		                AI_EVENT_STREAM_START);
		break;

	case CONTRACT_SAME_TEXT:
		if (p->chat != NULL)
			contract_peer(fx, p->chat);
		else
			contract_peer(fx, p->open, p->text, p->close);
		contract_turn(fx, FALSE);
		contract_assert_hello(fx);
		g_assert_cmpint(ai_response_get_stop_reason(fx->response), ==,
		                AI_STOP_REASON_END_TURN);
		break;

	case CONTRACT_TOOL:
		contract_peer(fx, p->open, p->tool, p->http ? "" : p->tool_done, p->text,
		              p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		contract_assert_tool(fx, 0);
		break;

	case CONTRACT_PARALLEL_TOOLS:
		contract_peer(fx, p->open, p->tool, p->tool2, p->http ? "" : p->tool2_done,
		              p->http ? "" : p->tool_done, p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		contract_assert_tool(fx, 0);
		contract_assert_tool(fx, 1);
		break;

	case CONTRACT_THINKING:
		contract_peer(fx, p->open, p->thinking, p->text, p->close);
		contract_turn(fx, TRUE);
		/* It is reported, and it is not part of the answer. */
		contract_assert_hello(fx);
		text = contract_joined(fx, AI_EVENT_THINKING_DELTA);
		g_assert_cmpstr(text, ==, "Hmm");
		break;

	case CONTRACT_USAGE:
		contract_peer(fx, p->open, p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		g_assert_cmpuint(contract_count(fx, AI_EVENT_USAGE), ==, 1);
		for (i = 0; i < fx->events->len; i++)
		{
			AiEvent *event = g_ptr_array_index(fx->events, i);

			if (ai_event_get_kind(event) != AI_EVENT_USAGE)
				continue;
			g_assert_nonnull(ai_event_get_usage(event));
			g_assert_cmpint(ai_usage_get_input_tokens(ai_event_get_usage(event)), ==, 5);
			g_assert_cmpint(ai_usage_get_output_tokens(ai_event_get_usage(event)), ==, 7);
		}
		g_assert_nonnull(ai_response_get_usage(fx->response));
		g_assert_cmpint(ai_usage_get_input_tokens(ai_response_get_usage(fx->response)), ==, 5);
		g_assert_cmpint(ai_usage_get_output_tokens(ai_response_get_usage(fx->response)), ==, 7);
		break;

	case CONTRACT_ERROR_EXIT_0:
		contract_peer(fx, p->error);
		contract_turn(fx, TRUE);
		g_assert_null(fx->response);
		g_assert_nonnull(fx->error);
		/* The peer's own words reach the caller. */
		g_assert_nonnull(strstr(fx->error->message, "the model broke"));
		break;

	case CONTRACT_AUTH:
		contract_fails_with(fx, p->auth, AI_ERROR_INVALID_API_KEY);
		break;

	case CONTRACT_RATE_LIMIT:
		contract_fails_with(fx, p->rate_limit, AI_ERROR_RATE_LIMITED);
		break;

	case CONTRACT_SESSION_LIMIT:
		contract_fails_with(fx, p->session_limit, AI_ERROR_SESSION_LIMIT);
		g_assert_true(ai_session_limit_notice_parse(fx->error->message, NULL));
		break;

	case CONTRACT_CANCEL_BEFORE:
		contract_peer(fx, p->open, p->text, p->close);
		g_cancellable_cancel(fx->cancellable);
		contract_turn(fx, TRUE);
		contract_assert_cancelled(fx);
		g_assert_cmpuint(contract_count(fx, AI_EVENT_TEXT_DELTA), ==, 0);
		break;

	case CONTRACT_CANCEL_DURING:
		fx->cancel_on = AI_EVENT_TEXT_DELTA;
		if (p->http)
			fx->server->hang = TRUE;
		contract_peer(fx, p->open, p->text, p->http ? "" : "hang\n");
		contract_turn(fx, TRUE);
		contract_assert_cancelled(fx);
		contract_assert_nothing_left(fx);
		g_assert_cmpuint(fx->answers, ==, 1);
		g_assert_cmpuint(fx->late_events, ==, 0);
		break;

	case CONTRACT_DEATH:
		contract_peer(fx, p->open, p->text, p->http ? "" : "exit 9\n");
		contract_turn(fx, TRUE);
		/* A piece of an answer is not an answer. */
		g_assert_null(fx->response);
		g_assert_nonnull(fx->error);
		g_assert_cmpuint(fx->answers, ==, 1);
		break;

	case CONTRACT_CUT_LINE:
	case CONTRACT_NO_NEWLINE:
	{
		/* The last line of the turn, and where in it the peer stops. */
		g_autofree gchar *close = g_strdup(p->close);
		g_autofree gchar *head = NULL;
		gchar *last;
		gchar *tail;

		/* Peer actions that say nothing are not output. */
		g_strchomp(close);
		if (!p->http && g_str_has_suffix(close, "\neof"))
			close[strlen(close) - strlen("\neof")] = '\0';
		last = strrchr(close, '\n');
		last = last != NULL ? last + 1 : close;
		head = g_strndup(close, (gsize)(last - close));
		tail = g_str_has_prefix(last, "send ") ? last + strlen("send ") : last;
		if (scenario == CONTRACT_CUT_LINE)
			tail[strlen(tail) / 2] = '\0';
		if (p->http)
			contract_peer(fx, p->open, p->text, head, tail);
		else
			contract_peer(fx, p->open, p->text, head, "raw ", tail, "\n",
			              scenario == CONTRACT_CUT_LINE ? "exit 9\n" : "exit 0\n");
		contract_turn(fx, TRUE);
		if (scenario == CONTRACT_CUT_LINE)
		{
			g_assert_null(fx->response);
			g_assert_nonnull(fx->error);
		}
		else
			contract_assert_hello(fx);
		break;
	}

	case CONTRACT_TWO_TURNS:
		contract_peer(fx, p->open, p->text, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		contract_turn(fx, TRUE);
		/* The second is its own: nothing of the first is in it. */
		contract_assert_hello(fx);
		text = contract_joined(fx, AI_EVENT_TEXT_DELTA);
		g_assert_cmpstr(text, ==, "Hello");
		break;

	case CONTRACT_UNKNOWN_EVENT:
		contract_peer(fx, p->open, p->unknown, p->text, p->unknown, p->close);
		contract_turn(fx, TRUE);
		contract_assert_hello(fx);
		break;

	case CONTRACT_DEADLINE:
		if (p->http)
		{
			fx->server->hang = TRUE;
			/* One second is the shortest it takes. */
			soup_session_set_timeout(
				ai_client_get_soup_session(AI_CLIENT(fx->client)), 1);
		}
		else
			ai_cli_client_set_process_timeout_ms(AI_CLI_CLIENT(fx->client), 300);
		contract_peer(fx, p->open, p->http ? "" : "hang\n");
		contract_turn(fx, TRUE);
		g_assert_null(fx->response);
		g_assert_nonnull(fx->error);
		if (!g_error_matches(fx->error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
			g_assert_error(fx->error, AI_ERROR, AI_ERROR_TIMEOUT);
		contract_assert_nothing_left(fx);
		break;

	case CONTRACT_DISPOSE:
	{
		gpointer weak = fx->client;
		guint seen;

		if (p->http)
			fx->server->hang = TRUE;
		contract_peer(fx, p->open, p->text, p->http ? "" : "hang\n");
		contract_start(fx, TRUE);
		while (contract_count(fx, AI_EVENT_TEXT_DELTA) == 0)
			g_main_context_iteration(NULL, TRUE);
		/* The turn holds the client; letting go of both ends it. */
		g_object_add_weak_pointer(fx->client, &weak);
		g_clear_object(&fx->client);
		g_cancellable_cancel(fx->cancellable);
		contract_wait(fx);
		seen = fx->events->len;
		contract_assert_nothing_left(fx);
		contract_linger(fx, 50);
		g_assert_null(weak);
		g_assert_cmpuint(fx->answers, ==, 1);
		g_assert_cmpuint(fx->events->len, ==, seen);
		break;
	}

	case CONTRACT_HEARTBEAT:
	{
		guint beat;

		if (p->http)
			fx->server->stall_ms = 400;
		contract_peer(fx, p->http ? "" : "sleep 0.4\n", p->open, p->text, p->close);
		contract_start(fx, TRUE);
		beat = g_timeout_add(5, on_contract_beat, fx);
		contract_wait(fx);
		g_source_remove(beat);
		contract_assert_hello(fx);
		/* 80 on an idle machine; one or two if the loop was held. */
		g_assert_cmpuint(fx->beats, >=, 8);
		break;
	}

	case CONTRACT_APPROVAL:
		contract_approval(fx);
		break;

	case CONTRACT_N_SCENARIOS:
	default:
		g_assert_not_reached();
	}
}

static void
contract_test(gconstpointer data)
{
	const ContractCase *test = data;
	const ContractRow *row = &test->provider->rows[test->scenario];
	Contract fx;

	if (row->verdict == CONTRACT_NOT)
	{
		g_autofree gchar *why = g_strdup_printf("not part of this provider: %s", row->why);

		g_test_skip(why);
		return;
	}
	if (row->verdict == CONTRACT_DEFECT && !g_test_subprocess())
	{
		g_autofree gchar *why = g_strdup_printf("known defect: %s", row->why);

		g_test_trap_subprocess(NULL, 60 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_DEFAULT);
		if (g_test_trap_has_passed())
		{
			g_test_message("%s %s passes now: take its CONTRACT_DEFECT row out",
			               test->provider->label, contract_names[test->scenario]);
			g_test_fail();
			return;
		}
		g_test_skip(why);
		return;
	}

	contract_setup(&fx, test->provider);
	contract_run(&fx, test->scenario);
	contract_teardown(&fx);
}

/* Nothing of the person running the suite is read or changed. */
static gchar *
contract_enter_sandbox(void)
{
	static const gchar *const homes[] = {
		"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME",
		"XDG_CACHE_HOME"
	};
	static const gchar *const drop[] = {
		"CLAUDE_CONFIG_DIR", "CODEX_HOME", "GROK_HOME", "PI_CODING_AGENT_DIR", "AI_ACP_COMMAND",
		"CLAUDE_CODE_PATH", "OPENCODE_PATH", "GROK_PATH", "AGY_PATH",
		"CURSOR_AGENT_PATH", "CURSOR_PATH", "CODEX_PATH", "PI_PATH", "OPENAI_BASE_URL",
		"OLLAMA_HOST", "AI_GLIB_WIRE_LOG", "AI_GLIB_TRACE"
	};
	gchar *home = g_dir_make_tmp("ai-contract-home-XXXXXX", NULL);
	guint i;

	g_assert_nonnull(home);
	for (i = 0; i < G_N_ELEMENTS(homes); i++)
		g_setenv(homes[i], home, TRUE);
	for (i = 0; i < G_N_ELEMENTS(drop); i++)
		g_unsetenv(drop[i]);

	return home;
}

/* Registers the whole table for each of @providers, and runs it. */
static gint
contract_main(
	gint                    *argc,
	gchar                 ***argv,
	const ContractProvider  *providers,
	guint                    n_providers
){
	g_autofree gchar *home = contract_enter_sandbox();
	g_autofree ContractCase *cases =
		g_new0(ContractCase, n_providers * CONTRACT_N_SCENARIOS);
	guint i;
	guint j;
	gint status;

	g_test_init(argc, argv, NULL);

	for (i = 0; i < n_providers; i++)
	{
		for (j = 0; j < CONTRACT_N_SCENARIOS; j++)
		{
			ContractCase *test = &cases[i * CONTRACT_N_SCENARIOS + j];
			g_autofree gchar *path = g_strdup_printf("/provider-contract/%s/%s",
				providers[i].label, contract_names[j]);

			test->provider = &providers[i];
			test->scenario = (ContractScenario)j;
			/* A verdict is a claim somebody has to be able to check. */
			g_assert_true(providers[i].rows[j].verdict == CONTRACT_MEETS ||
			              providers[i].rows[j].why != NULL);
			g_test_add_data_func(path, test, contract_test);
		}
	}
	status = g_test_run();
	g_rmdir(home);

	return status;
}
