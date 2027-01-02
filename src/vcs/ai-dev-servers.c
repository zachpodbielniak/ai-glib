/*
 * ai-dev-servers.c - What a session is serving on this machine
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Read from /proc: who listens on TCP, who owns that socket, and whether
 * that process is the session's. It is when it descends from a process the
 * session started, when it did at an earlier look and is still the same
 * process, or when AI_GLIB_SESSION in its environment names the session --
 * which is how one is found that a CLI put in a session of its own and
 * then left behind.
 *
 * A pid is never trusted by itself. It goes with the process's start time,
 * and a signal goes through a pidfd opened before the start time is
 * compared, so it cannot reach whoever has the number next.
 */

#include "vcs/ai-dev-servers.h"
#include "vcs/ai-vcs-private.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define STOP_GRACE_MS (5000)
#define MAX_PROC_FILE (4 * 1024 * 1024)

/* ================================================================
 * AiDevServer
 * ================================================================ */

struct _AiDevServer
{
	GObject   parent_instance;
	gint      pid;
	guint64   start;
	guint     port;
	gchar    *address;
	gchar    *command;
	gchar    *url;
};
/**
 * AiDevServer:
 *
 * One of them.
 */
G_DEFINE_TYPE(AiDevServer, ai_dev_server, G_TYPE_OBJECT)

static void
ai_dev_server_finalize(GObject *object)
{
	AiDevServer *self = AI_DEV_SERVER(object);

	g_free(self->address);
	g_free(self->command);
	g_free(self->url);
	G_OBJECT_CLASS(ai_dev_server_parent_class)->finalize(object);
}

static void
ai_dev_server_class_init(AiDevServerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_dev_server_finalize;
}

static void
ai_dev_server_init(AiDevServer *self)
{
	(void)self;
}

/**
 * ai_dev_server_get_pid:
 * @self: a server
 *
 * Returns: its process id, to show; stop it with ai_dev_servers_stop()
 */
gint
ai_dev_server_get_pid(AiDevServer *self)
{
	g_return_val_if_fail(AI_IS_DEV_SERVER(self), 0);
	return self->pid;
}

/**
 * ai_dev_server_get_port:
 * @self: a server
 *
 * Returns: the port it listens on
 */
guint
ai_dev_server_get_port(AiDevServer *self)
{
	g_return_val_if_fail(AI_IS_DEV_SERVER(self), 0);
	return self->port;
}

/**
 * ai_dev_server_get_address:
 * @self: a server
 *
 * Returns: (transfer none): the address it listens on; `0.0.0.0` and `::`
 *   answer the whole network
 */
const gchar *
ai_dev_server_get_address(AiDevServer *self)
{
	g_return_val_if_fail(AI_IS_DEV_SERVER(self), NULL);
	return self->address;
}

/**
 * ai_dev_server_get_command:
 * @self: a server
 *
 * Returns: (transfer none): its command line, with control characters
 *   spelled out
 */
const gchar *
ai_dev_server_get_command(AiDevServer *self)
{
	g_return_val_if_fail(AI_IS_DEV_SERVER(self), NULL);
	return self->command;
}

/**
 * ai_dev_server_get_url:
 * @self: a server
 *
 * Returns: (transfer none): where a browser would find it. Whether it
 *   speaks HTTP is not known.
 */
const gchar *
ai_dev_server_get_url(AiDevServer *self)
{
	g_return_val_if_fail(AI_IS_DEV_SERVER(self), NULL);
	return self->url;
}

/* ================================================================
 * AiDevServers
 * ================================================================ */

typedef struct
{
	gint     pid;
	gint     parent;
	guint64  start;
} Process;

struct _AiDevServers
{
	GObject  parent_instance;
	gchar   *session;
	GMutex   lock;
	GArray  *known;   /* Process: started by the session, or found before */
};
/**
 * AiDevServers:
 *
 * The listening servers a session's programs started.
 */
G_DEFINE_TYPE(AiDevServers, ai_dev_servers, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_SESSION,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

static void
ai_dev_servers_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	if (id == PROP_SESSION)
		g_value_set_string(value, AI_DEV_SERVERS(object)->session);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_dev_servers_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	if (id == PROP_SESSION)
		AI_DEV_SERVERS(object)->session = g_value_dup_string(value);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_dev_servers_finalize(GObject *object)
{
	AiDevServers *self = AI_DEV_SERVERS(object);

	g_free(self->session);
	g_array_unref(self->known);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(ai_dev_servers_parent_class)->finalize(object);
}

static void
ai_dev_servers_class_init(AiDevServersClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_dev_servers_get_property;
	object_class->set_property = ai_dev_servers_set_property;
	object_class->finalize = ai_dev_servers_finalize;
	/**
	 * AiDevServers:session:
	 *
	 * Processes with `AI_GLIB_SESSION` set to this are the session's too.
	 */
	properties[PROP_SESSION] = g_param_spec_string("session", "Session", "Whose servers", NULL,
	                                               G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_dev_servers_init(AiDevServers *self)
{
	g_mutex_init(&self->lock);
	self->known = g_array_new(FALSE, FALSE, sizeof(Process));
}

/**
 * ai_dev_servers_new:
 * @session: (nullable): the session's id. Start its programs with
 *   `AI_GLIB_SESSION` set to it, and those that leave the process tree are
 *   found as well.
 *
 * Returns: (transfer full): a session's servers
 */
AiDevServers *
ai_dev_servers_new(const gchar *session)
{
	return g_object_new(AI_TYPE_DEV_SERVERS, "session", session, NULL);
}

/* ---- /proc ---------------------------------------------------------------- */

/* A /proc file has no size, so it is read until it ends. */
static gchar *
read_proc(gsize *length, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static gchar *
read_proc(gsize *length, const gchar *format, ...)
{
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	gchar buffer[8192];
	va_list args;
	gint fd;

	va_start(args, format);
	path = g_strdup_vprintf(format, args);
	va_end(args);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	while (text->len < MAX_PROC_FILE)
	{
		gssize n = read(fd, buffer, sizeof buffer);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		g_string_append_len(text, buffer, n);
	}
	close(fd);
	if (length != NULL)
		*length = text->len;
	return g_string_free(g_steal_pointer(&text), FALSE);
}

static gboolean
read_process(gint pid, Process *process)
{
	g_autofree gchar *text = read_proc(NULL, "/proc/%d/stat", pid);
	const gchar *p = text != NULL ? strrchr(text, ')') : NULL;
	g_auto(GStrv) fields = NULL;

	/* The name is in parentheses and may hold any of this; the last ")"
	 * ends it. From there: state, parent, ..., start time as the 20th. */
	if (p == NULL || p[1] == '\0')
		return FALSE;
	fields = g_strsplit(p + 2, " ", -1);
	if (g_strv_length(fields) < 20)
		return FALSE;
	process->pid = pid;
	process->parent = (gint)g_ascii_strtoll(fields[1], NULL, 10);
	process->start = g_ascii_strtoull(fields[19], NULL, 10);
	return process->start != 0 && *fields[0] != 'Z';
}

static GArray *
read_processes(void)
{
	GArray *all = g_array_new(FALSE, FALSE, sizeof(Process));
	g_autoptr(GDir) dir = g_dir_open("/proc", 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		Process process;

		if (g_ascii_isdigit(*name) && read_process(atoi(name), &process))
			g_array_append_val(all, process);
	}
	return all;
}

/**
 * ai_dev_servers_add_process:
 * @self: a session's servers
 * @pid: a process the session started
 *
 * It and everything it starts are the session's. Call it while the process
 * runs: its start time is noted, and the number means nothing later.
 *
 * Returns: whether there is such a process
 */
gboolean
ai_dev_servers_add_process(AiDevServers *self, gint pid)
{
	Process process;

	g_return_val_if_fail(AI_IS_DEV_SERVERS(self), FALSE);
	if (pid <= 1 || !read_process(pid, &process))
		return FALSE;
	g_mutex_lock(&self->lock);
	g_array_append_val(self->known, process);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

static gboolean
is_marked(AiDevServers *self, gint pid)
{
	gsize length = 0;
	g_autofree gchar *environment = self->session != NULL ? read_proc(&length, "/proc/%d/environ", pid) : NULL;
	g_autofree gchar *wanted = NULL;
	const gchar *p;

	if (environment == NULL)
		return FALSE;
	wanted = g_strconcat("AI_GLIB_SESSION=", self->session, NULL);
	for (p = environment; p < environment + length; p += strlen(p) + 1)
		if (g_str_equal(p, wanted))
			return TRUE;
	return FALSE;
}

/* Every process of the session, which is also what is remembered. */
static GHashTable *
own_processes(AiDevServers *self, GArray *all)
{
	GHashTable *own = g_hash_table_new(g_direct_hash, g_direct_equal);
	gboolean grew = TRUE;
	guint i, k;

	g_mutex_lock(&self->lock);
	for (i = 0; i < all->len; i++)
	{
		Process *process = &g_array_index(all, Process, i);
		gboolean mine = FALSE;

		for (k = 0; k < self->known->len && !mine; k++)
		{
			const Process *known = &g_array_index(self->known, Process, k);

			mine = known->pid == process->pid && known->start == process->start;
		}
		if (mine || is_marked(self, process->pid))
			g_hash_table_insert(own, GINT_TO_POINTER(process->pid), process);
	}
	while (grew)
	{
		grew = FALSE;
		for (i = 0; i < all->len; i++)
		{
			Process *process = &g_array_index(all, Process, i);

			if (!g_hash_table_contains(own, GINT_TO_POINTER(process->pid)) &&
			    g_hash_table_contains(own, GINT_TO_POINTER(process->parent)))
			{
				g_hash_table_insert(own, GINT_TO_POINTER(process->pid), process);
				grew = TRUE;
			}
		}
	}
	g_array_set_size(self->known, 0);
	for (i = 0; i < all->len; i++)
	{
		const Process *process = &g_array_index(all, Process, i);

		if (g_hash_table_contains(own, GINT_TO_POINTER(process->pid)))
			g_array_append_val(self->known, *process);
	}
	g_mutex_unlock(&self->lock);
	return own;
}

/* ---- listening sockets ------------------------------------------------------ */

typedef struct
{
	gchar *address;
	guint  port;
} Listener;

static void
listener_free(gpointer data)
{
	Listener *listener = data;

	g_free(listener->address);
	g_free(listener);
}

/* "0100007F:1F90", each 32 bits in the machine's own byte order. */
static gchar *
read_address(const gchar *text, guint *port)
{
	g_autoptr(GInetAddress) address = NULL;
	guint32 words[4] = { 0 };
	const gchar *colon = strchr(text, ':');
	gsize digits = colon != NULL ? (gsize)(colon - text) : 0, i;

	if (digits != 8 && digits != 32)
		return NULL;
	for (i = 0; i < digits / 8; i++)
	{
		gchar part[9];

		memcpy(part, text + 8 * i, 8);
		part[8] = '\0';
		words[i] = (guint32)g_ascii_strtoull(part, NULL, 16);
	}
	*port = (guint)g_ascii_strtoull(colon + 1, NULL, 16);
	address = g_inet_address_new_from_bytes((const guint8 *)words,
	                                        digits == 8 ? G_SOCKET_FAMILY_IPV4 : G_SOCKET_FAMILY_IPV6);
	return g_inet_address_to_string(address);
}

/* Inode of the socket, as text, to Listener. */
static GHashTable *
read_listeners(void)
{
	static const gchar *const files[] = { "/proc/net/tcp", "/proc/net/tcp6" };
	GHashTable *listeners = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, listener_free);
	gsize f;

	for (f = 0; f < G_N_ELEMENTS(files); f++)
	{
		g_autofree gchar *text = read_proc(NULL, "%s", files[f]);
		g_auto(GStrv) lines = text != NULL ? g_strsplit(text, "\n", -1) : NULL;
		gsize i;

		for (i = 1; lines != NULL && lines[0] != NULL && lines[i] != NULL; i++)
		{
			g_auto(GStrv) raw = g_strsplit_set(lines[i], " \t", -1);
			const gchar *fields[10];
			guint n = 0, port = 0;
			gsize k;
			gchar *address;
			Listener *listener;

			for (k = 0; raw[k] != NULL && n < G_N_ELEMENTS(fields); k++)
				if (*raw[k] != '\0')
					fields[n++] = raw[k];
			/* sl, local, remote, state, ..., inode; 0A is LISTEN. */
			if (n < 10 || !g_str_equal(fields[3], "0A") || (address = read_address(fields[1], &port)) == NULL)
				continue;
			listener = g_new0(Listener, 1);
			listener->address = address;
			listener->port = port;
			g_hash_table_insert(listeners, g_strdup(fields[9]), listener);
		}
	}
	return listeners;
}

static gchar *
read_command(gint pid)
{
	gsize length = 0, i;
	g_autofree gchar *text = read_proc(&length, "/proc/%d/cmdline", pid);

	if (text == NULL || length == 0)
		return g_strdup("?");
	while (length > 0 && text[length - 1] == '\0')
		length--;
	length = MIN(length, 4096);
	for (i = 0; i < length; i++)
		if (text[i] == '\0')
			text[i] = ' ';
	text[length] = '\0';
	return ai_vcs_display_path(text);
}

static void
add_servers_of(const Process *process, GHashTable *listeners, GHashTable *seen, GPtrArray *servers)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%d/fd", process->pid);
	DIR *dir = opendir(path);
	struct dirent *entry;

	while (dir != NULL && (entry = readdir(dir)) != NULL)
	{
		gchar target[64];
		gssize n = readlinkat(dirfd(dir), entry->d_name, target, sizeof target - 1);
		const Listener *listener;
		AiDevServer *server;
		g_autoptr(GInetAddress) address = NULL;
		const gchar *host;
		gchar *key;

		if (n <= 9 || strncmp(target, "socket:[", 8) != 0)
			continue;
		target[n - 1] = '\0';
		listener = g_hash_table_lookup(listeners, target + 8);
		if (listener == NULL)
			continue;
		/* One port on IPv4 and IPv6, or inherited by a child, is one server;
		 * the parent comes first and is the one to stop. */
		key = g_strdup_printf("%u", listener->port);
		if (!g_hash_table_add(seen, key))
			continue;
		server = g_object_new(AI_TYPE_DEV_SERVER, NULL);
		server->pid = process->pid;
		server->start = process->start;
		server->port = listener->port;
		server->address = g_strdup(listener->address);
		server->command = read_command(process->pid);
		address = g_inet_address_new_from_string(listener->address);
		host = address == NULL || g_inet_address_get_is_any(address) || g_inet_address_get_is_loopback(address)
			? "localhost" : listener->address;
		server->url = g_strdup_printf(strchr(host, ':') != NULL ? "http://[%s]:%u/" : "http://%s:%u/", host,
		                              listener->port);
		g_ptr_array_add(servers, server);
	}
	if (dir != NULL)
		closedir(dir);
}

static gint
compare_starts(gconstpointer a, gconstpointer b)
{
	const Process *left = *(Process *const *)a;
	const Process *right = *(Process *const *)b;

	return left->start != right->start ? (left->start < right->start ? -1 : 1) : left->pid - right->pid;
}

static gint
compare_ports(gconstpointer a, gconstpointer b)
{
	return (gint)((const AiDevServer *)a)->port - (gint)((const AiDevServer *)b)->port;
}

/**
 * ai_dev_servers_list:
 * @self: a session's servers
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Everything of the session that listens on TCP now. One inside a container
 * has a network of its own and is not seen. Blocks.
 *
 * Returns: (transfer full) (element-type AiDevServer) (nullable): them, by
 *   port; %NULL without @error when there are none
 */
GList *
ai_dev_servers_list(AiDevServers *self, GCancellable *cancellable, GError **error)
{
	g_autoptr(GArray) all = NULL;
	g_autoptr(GHashTable) own = NULL;
	g_autoptr(GHashTable) listeners = NULL;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GPtrArray) servers = NULL;
	g_autoptr(GPtrArray) processes = NULL;
	GHashTableIter iter;
	gpointer process;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_DEV_SERVERS(self), NULL);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	all = read_processes();
	own = own_processes(self, all);
	listeners = read_listeners();
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	servers = g_ptr_array_new();
	processes = g_ptr_array_new();
	g_hash_table_iter_init(&iter, own);
	while (g_hash_table_iter_next(&iter, NULL, &process))
		g_ptr_array_add(processes, process);
	g_ptr_array_sort(processes, compare_starts);
	for (i = 0; i < processes->len; i++)
		add_servers_of(g_ptr_array_index(processes, i), listeners, seen, servers);
	for (i = 0; i < servers->len; i++)
		list = g_list_insert_sorted(list, g_ptr_array_index(servers, i), compare_ports);
	return list;
}

/* ---- stopping one --------------------------------------------------------------- */

static gboolean
same_process(AiDevServer *server)
{
	Process now;

	return read_process(server->pid, &now) && now.start == server->start;
}

static gint
send_signal(gint pidfd, AiDevServer *server, gint number)
{
#ifdef SYS_pidfd_send_signal
	if (pidfd >= 0)
		return (gint)syscall(SYS_pidfd_send_signal, pidfd, number, NULL, 0);
#endif
	return same_process(server) ? kill(server->pid, number) : 0;
}

/* Waits for the process to end, at most @grace_ms. */
static gboolean
wait_for_end(gint pidfd, AiDevServer *server, gint grace_ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)grace_ms * 1000;

	while (g_get_monotonic_time() < deadline)
	{
		if (pidfd >= 0)
		{
			struct pollfd fd;

			fd.fd = pidfd;
			fd.events = POLLIN;
			fd.revents = 0;
			if (poll(&fd, 1, 50) > 0)
				return TRUE;
		}
		else
			g_usleep(50 * 1000);
		if (!same_process(server))
			return TRUE;
	}
	return FALSE;
}

/**
 * ai_dev_servers_stop:
 * @self: a session's servers
 * @server: one that ai_dev_servers_list() gave
 * @cancellable: (nullable): cancellation, until the process is told to end
 * @error: return location for an error
 *
 * Asks the process to end, and ends it after five seconds if it does not.
 * Only that process gets the signal. When it is gone already, or its pid
 * belongs to another process now, nothing is signalled and that is a
 * success. Blocks for as long as it takes.
 *
 * Returns: whether the process is gone
 */
gboolean
ai_dev_servers_stop(AiDevServers *self, AiDevServer *server, GCancellable *cancellable, GError **error)
{
	gint pidfd = -1;
	gboolean gone = FALSE;

	g_return_val_if_fail(AI_IS_DEV_SERVERS(self), FALSE);
	g_return_val_if_fail(AI_IS_DEV_SERVER(server), FALSE);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	if (server->pid == getpid())
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "That is this program itself");
		return FALSE;
	}
#ifdef SYS_pidfd_open
	pidfd = (gint)syscall(SYS_pidfd_open, server->pid, 0);
#endif
	/* After opening: the descriptor is of whoever has the pid now, and this
	 * says whether that is still the server. */
	if (!same_process(server))
		gone = TRUE;
	else if (send_signal(pidfd, server, SIGTERM) != 0 && errno != ESRCH)
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot stop process %d: %s", server->pid,
		            g_strerror(errno));
	else
	{
		gone = wait_for_end(pidfd, server, STOP_GRACE_MS);
		if (!gone)
		{
			send_signal(pidfd, server, SIGKILL);
			gone = wait_for_end(pidfd, server, 2000);
			if (!gone)
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Process %d did not end", server->pid);
		}
	}
	if (pidfd >= 0)
		close(pidfd);
	return gone;
}

/* ---- async -------------------------------------------------------------------- */

static gpointer
do_list(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	GError *local = NULL;
	GList *list = ai_dev_servers_list(source, cancellable, &local);

	(void)data;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_dev_servers_list_async:
 * @self: a session's servers
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_dev_servers_list() on a worker.
 */
void
ai_dev_servers_list_async(AiDevServers *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                          gpointer user_data)
{
	g_return_if_fail(AI_IS_DEV_SERVERS(self));
	ai_vcs_run_async(self, ai_dev_servers_list_async, do_list, NULL, NULL, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_dev_servers_list_finish:
 * @self: a session's servers
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiDevServer) (nullable): them, by
 *   port
 */
GList *
ai_dev_servers_list_finish(AiDevServers *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_dev_servers_list_async, result, error));
}

static gpointer
do_stop(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	return GINT_TO_POINTER(ai_dev_servers_stop(source, data, cancellable, error));
}

/**
 * ai_dev_servers_stop_async:
 * @self: a session's servers
 * @server: one that ai_dev_servers_list() gave
 * @cancellable: (nullable): cancellation, until the process is told to end
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_dev_servers_stop() on a worker.
 */
void
ai_dev_servers_stop_async(AiDevServers *self, AiDevServer *server, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
	g_return_if_fail(AI_IS_DEV_SERVERS(self));
	g_return_if_fail(AI_IS_DEV_SERVER(server));
	ai_vcs_run_async(self, ai_dev_servers_stop_async, do_stop, g_object_ref(server), g_object_unref, NULL,
	                 cancellable, callback, user_data);
}

/**
 * ai_dev_servers_stop_finish:
 * @self: a session's servers
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether the process is gone
 */
gboolean
ai_dev_servers_stop_finish(AiDevServers *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_dev_servers_stop_async, result, error) != NULL;
}
