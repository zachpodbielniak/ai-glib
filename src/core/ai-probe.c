/*
 * ai-probe.c - Asking a program one bounded question
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>

#include "core/ai-cli-client-private.h"
#include "core/ai-probe-private.h"
#include "core/ai-subprocess-util.h"

/* How long a program that closed its output has to exit. */
#define PROBE_EXIT_MS (1000)

/* Between SIGTERM and SIGKILL: a probe holds nothing worth saving. */
#define PROBE_KILL_GRACE_MS (500)

void
ai_probe_result_clear(AiProbeResult *result)
{
	g_clear_pointer(&result->out, g_free);
	g_clear_pointer(&result->err, g_free);
}

static gboolean
on_probe_exit_deadline(gpointer user_data)
{
	g_cancellable_cancel(G_CANCELLABLE(user_data));
	return G_SOURCE_REMOVE;
}

typedef struct
{
	gboolean done;
	gboolean exited;
} ProbeWait;

static void
on_probe_waited(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ProbeWait *wait = user_data;

	wait->exited = g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	wait->done = TRUE;
}

/* Whether @child exits within @timeout_ms.  Runs a context of its own. */
static gboolean
wait_exit(GSubprocess *child, guint timeout_ms)
{
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GCancellable) stop = g_cancellable_new();
	GSource *deadline = g_timeout_source_new(timeout_ms);
	ProbeWait wait = { FALSE, FALSE };

	g_main_context_push_thread_default(context);
	g_source_set_callback(deadline, on_probe_exit_deadline, stop, NULL);
	g_source_attach(deadline, context);
	g_subprocess_wait_async(child, stop, on_probe_waited, &wait);
	while (!wait.done)
		g_main_context_iteration(context, TRUE);
	g_source_destroy(deadline);
	g_source_unref(deadline);
	g_main_context_pop_thread_default(context);

	return wait.exited;
}

/* One read into @into.  FALSE at the end of the stream. */
static gboolean
read_some(gint fd, GString *into, gboolean *truncated)
{
	gchar buffer[4096];
	gssize got = read(fd, buffer, sizeof buffer);

	if (got < 0)
		return errno == EINTR || errno == EAGAIN;
	if (got == 0)
		return FALSE;
	if (into->len + (gsize)got > AI_PROBE_MAX_BYTES)
	{
		*truncated = TRUE;
		got = (gssize)(AI_PROBE_MAX_BYTES - into->len);
	}
	g_string_append_len(into, buffer, got);

	return TRUE;
}

/* Questions are far smaller than a pipe holds, so this does not block. */
static void
send_input(GSubprocess *child, const gchar *input)
{
	GOutputStream *in = g_subprocess_get_stdin_pipe(child);

	if (in == NULL || input == NULL || strlen(input) > 4096)
		return;
	ai_subprocess_ignore_sigpipe();
	(void)g_output_stream_write_all(in, input, strlen(input), NULL, NULL, NULL);
}

gboolean
ai_probe_run(
	GSubprocessLauncher  *launcher,
	const gchar * const  *argv,
	const gchar          *input,
	AiProbeComplete       complete,
	gpointer              user_data,
	guint                 timeout_ms,
	GCancellable         *cancellable,
	AiProbeResult        *result,
	GError              **error
){
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	g_autoptr(GString) err = g_string_new(NULL);
	GPollFD fds[3];
	gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
	gboolean have_cancel;
	gboolean cancelled = FALSE;

	memset(result, 0, sizeof *result);
	result->status = -1;

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	child = ai_cli_launcher_spawnv(launcher, argv, error);
	if (child == NULL)
		return FALSE;
	send_input(child, input);

	memset(fds, 0, sizeof fds);
	fds[0].fd = g_unix_input_stream_get_fd(
		G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child)));
	fds[1].fd = g_unix_input_stream_get_fd(
		G_UNIX_INPUT_STREAM(g_subprocess_get_stderr_pipe(child)));
	fds[0].events = fds[1].events = G_IO_IN | G_IO_HUP | G_IO_ERR;
	fds[2].fd = -1;
	have_cancel = cancellable != NULL && g_cancellable_make_pollfd(cancellable, &fds[2]);

	while (fds[0].fd >= 0 || fds[1].fd >= 0)
	{
		gint64 left = (deadline - g_get_monotonic_time()) / 1000;

		if (left <= 0)
		{
			result->timed_out = TRUE;
			break;
		}
		if (g_poll(fds, 3, (gint)MIN(left, 60000)) < 0 && errno != EINTR)
			break;
		if (g_cancellable_is_cancelled(cancellable))
		{
			cancelled = TRUE;
			break;
		}
		/* A negative fd is one poll() leaves alone. */
		if (fds[0].fd >= 0 && fds[0].revents != 0 &&
		    !read_some(fds[0].fd, out, &result->truncated))
			fds[0].fd = -1;
		if (fds[1].fd >= 0 && fds[1].revents != 0 &&
		    !read_some(fds[1].fd, err, &result->truncated))
			fds[1].fd = -1;
		if (result->truncated)
			break;
		if (complete != NULL && complete(out, user_data))
		{
			result->complete = TRUE;
			break;
		}
	}
	if (have_cancel)
		g_cancellable_release_fd(cancellable);

	/* It ended by itself, or it is ended. */
	if (fds[0].fd < 0 && fds[1].fd < 0 && wait_exit(child, PROBE_EXIT_MS))
	{
		if (g_subprocess_get_if_exited(child))
			result->status = g_subprocess_get_exit_status(child);
	}
	else
		ai_subprocess_kill_tree(child, PROBE_KILL_GRACE_MS);

	if (cancelled)
	{
		g_cancellable_set_error_if_cancelled(cancellable, error);
		return FALSE;
	}

	result->out = g_utf8_make_valid(out->str, (gssize)out->len);
	result->err = g_utf8_make_valid(err->str, (gssize)err->len);

	return TRUE;
}

gchar *
ai_probe_find_version(const gchar *text)
{
	const gchar *at;

	for (at = text; at != NULL && *at != '\0'; at++)
	{
		const gchar *end = at;
		guint dots = 0;

		/* A number that starts here, and not in the middle of a word. */
		if (!g_ascii_isdigit(*at) ||
		    (at > text && (g_ascii_isdigit(at[-1]) || at[-1] == '.' ||
		                   (g_ascii_isalpha(at[-1]) && at[-1] != 'v'))))
			continue;
		while (g_ascii_isdigit(*end) ||
		       (*end == '.' && g_ascii_isdigit(end[1])))
		{
			if (*end == '.')
				dots++;
			end++;
		}
		if (dots >= 1 && end - at <= 32)
			return g_strndup(at, (gsize)(end - at));
		at = end - 1;
	}

	return NULL;
}

gint
ai_probe_compare_versions(const gchar *a, const gchar *b)
{
	while (*a != '\0' || *b != '\0')
	{
		gchar *next_a = NULL;
		gchar *next_b = NULL;
		guint64 x = g_ascii_strtoull(a, &next_a, 10);
		guint64 y = g_ascii_strtoull(b, &next_b, 10);

		if (x != y)
			return x < y ? -1 : 1;
		/* No digits to read: the rest is not a version. */
		if (next_a == a && next_b == b)
			return 0;
		a = *next_a == '.' ? next_a + 1 : next_a;
		b = *next_b == '.' ? next_b + 1 : next_b;
	}

	return 0;
}
