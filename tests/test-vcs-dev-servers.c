/*
 * test-vcs-dev-servers.c - Who listens, and only the right one is stopped
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The servers are this program itself, started again with --listen.
 */

#include "test-vcs-util.h"

#include <signal.h>
#include <sys/wait.h>

static gchar *self_path = NULL;

/* Listens on a port of its own choosing, says which, and waits. */
static int
listen_main(const gchar *mode)
{
	g_autoptr(GSocketListener) listener = g_socket_listener_new();
	g_autoptr(GInetAddress) any = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) error = NULL;

	if (g_str_equal(mode, "stubborn"))
		signal(SIGTERM, SIG_IGN);
	any = g_inet_address_new_from_string(g_str_equal(mode, "ipv6") ? "::1" : "127.0.0.1");
	address = g_inet_socket_address_new(any, 0);
	if (!g_socket_listener_add_address(listener, address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &bound,
	                                   &error))
	{
		g_printerr("%s\n", error->message);
		return 1;
	}
	g_print("%u\n", g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound)));
	fflush(stdout);
	sleep(60);
	return 0;
}

static GSubprocess *
start(const gchar *const *argv, const gchar *session, guint *port)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	g_autoptr(GDataInputStream) lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	GSubprocess *child;

	if (session != NULL)
		g_subprocess_launcher_setenv(launcher, "AI_GLIB_SESSION", session, TRUE);
	child = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	lines = g_data_input_stream_new(g_subprocess_get_stdout_pipe(child));
	g_filter_input_stream_set_close_base_stream(G_FILTER_INPUT_STREAM(lines), FALSE);
	line = g_data_input_stream_read_line(lines, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(line);
	*port = (guint)g_ascii_strtoull(line, NULL, 10);
	g_assert_cmpuint(*port, >, 0);
	return child;
}

static gint
pid_of(GSubprocess *child)
{
	return (gint)g_ascii_strtoll(g_subprocess_get_identifier(child), NULL, 10);
}

static void
finish(GSubprocess *child)
{
	g_subprocess_force_exit(child);
	g_subprocess_wait(child, NULL, NULL);
}

static void
test_tree(void)
{
	const gchar *direct[] = { self_path, "--listen", "plain", NULL };
	g_autofree gchar *line = g_strdup_printf("'%s' --listen ipv6 & wait", self_path);
	const gchar *shell[] = { "sh", "-c", line, NULL };
	g_autoptr(AiDevServers) servers = ai_dev_servers_new(NULL);
	g_autoptr(AiDevServers) strangers = ai_dev_servers_new("somebody");
	g_autoptr(GSubprocess) own = NULL;
	g_autoptr(GSubprocess) parent = NULL;
	g_autoptr(GSubprocess) foreign = NULL;
	g_autolist(AiDevServer) list = NULL;
	g_autolist(AiDevServer) later = NULL;
	g_autolist(AiDevServer) none = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	guint own_port, child_port, foreign_port;
	gint grandchild = 0;
	GList *l;

	g_assert_null(ai_dev_servers_list(servers, NULL, &error));
	g_assert_no_error(error);
	g_assert_false(ai_dev_servers_add_process(servers, 1));
	g_assert_false(ai_dev_servers_add_process(servers, G_MAXINT));
	own = start(direct, NULL, &own_port);
	parent = start(shell, NULL, &child_port);
	foreign = start(direct, NULL, &foreign_port);
	g_assert_true(ai_dev_servers_add_process(servers, pid_of(own)));
	g_assert_true(ai_dev_servers_add_process(servers, pid_of(parent)));
	list = ai_dev_servers_list(servers, NULL, &error);
	g_assert_cmpuint(g_list_length(list), ==, 2);
	for (l = list; l != NULL; l = l->next)
	{
		AiDevServer *server = l->data;

		g_assert_cmpuint(ai_dev_server_get_port(server), !=, foreign_port);
		g_assert_nonnull(strstr(ai_dev_server_get_command(server), "--listen"));
		if (ai_dev_server_get_port(server) == child_port)
		{
			grandchild = ai_dev_server_get_pid(server);
			g_assert_cmpint(grandchild, !=, pid_of(parent));
			g_assert_cmpstr(ai_dev_server_get_address(server), ==, "::1");
			url = g_strdup(ai_dev_server_get_url(server));
		}
		else
			g_assert_cmpint(ai_dev_server_get_pid(server), ==, pid_of(own));
	}
	g_assert_cmpint(grandchild, !=, 0);
	g_assert_true(g_str_has_prefix(url, "http://localhost:"));
	none = ai_dev_servers_list(strangers, NULL, NULL);
	g_assert_null(none);

	/* Its parent is gone and it belongs to init: still the session's. */
	finish(parent);
	later = ai_dev_servers_list(servers, NULL, NULL);
	g_assert_cmpuint(g_list_length(later), ==, 2);
	for (l = later; l != NULL; l = l->next)
		g_assert_true(ai_dev_servers_stop(servers, l->data, NULL, &error));
	g_assert_no_error(error);
	g_assert_null(ai_dev_servers_list(servers, NULL, NULL));
	/* The one that was never ours is still there. */
	g_assert_nonnull(g_subprocess_get_identifier(foreign));
	finish(foreign);
}

/* Started behind setsid and left: only the environment tells. */
static void
test_marked(void)
{
	g_autofree gchar *line = g_strdup_printf("setsid '%s' --listen plain &", self_path);
	const gchar *shell[] = { "sh", "-c", line, NULL };
	g_autoptr(AiDevServers) servers = ai_dev_servers_new("session-7");
	g_autoptr(AiDevServers) prefix = ai_dev_servers_new("session-");
	g_autoptr(GSubprocess) child = NULL;
	g_autolist(AiDevServer) list = NULL;
	guint port;

	child = start(shell, "session-7", &port);
	g_subprocess_wait(child, NULL, NULL);
	list = ai_dev_servers_list(servers, NULL, NULL);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_assert_cmpuint(ai_dev_server_get_port(list->data), ==, port);
	g_assert_null(ai_dev_servers_list(prefix, NULL, NULL));
	g_assert_true(ai_dev_servers_stop(servers, list->data, NULL, NULL));
	/* Twice is once. */
	g_assert_true(ai_dev_servers_stop(servers, list->data, NULL, NULL));
}

/* It will not go, and the loop does not wait for it. */
static void
test_stubborn(void)
{
	const gchar *argv[] = { self_path, "--listen", "stubborn", NULL };
	g_autoptr(AiDevServers) servers = ai_dev_servers_new(NULL);
	g_autoptr(GSubprocess) child = NULL;
	g_autolist(AiDevServer) list = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	VcsWait wait = { 0 };
	guint port;

	child = start(argv, NULL, &port);
	g_assert_true(ai_dev_servers_add_process(servers, pid_of(child)));
	ai_dev_servers_list_async(servers, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	list = ai_dev_servers_list_finish(servers, result, &error);
	g_assert_cmpuint(g_list_length(list), ==, 1);
	g_clear_object(&result);
	wait.beats = 0;
	ai_dev_servers_stop_async(servers, list->data, NULL, vcs_wait_done, &wait);
	result = vcs_wait_run(&wait);
	g_assert_true(ai_dev_servers_stop_finish(servers, result, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(wait.beats, >, 100);
	g_subprocess_wait(child, NULL, NULL);
	g_assert_true(g_subprocess_get_if_signaled(child));
	g_assert_cmpint(g_subprocess_get_term_sig(child), ==, SIGKILL);
}

int
main(int argc, char **argv)
{
	self_path = realpath("/proc/self/exe", NULL);
	if (argc == 3 && g_str_equal(argv[1], "--listen"))
		return listen_main(argv[2]);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/vcs/dev-servers/tree", test_tree);
	g_test_add_func("/vcs/dev-servers/marked", test_marked);
	g_test_add_func("/vcs/dev-servers/stubborn", test_stubborn);
	{
		gint status = g_test_run();

		free(self_path);
		return status;
	}
}
