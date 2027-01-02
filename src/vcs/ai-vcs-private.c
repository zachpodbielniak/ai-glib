/*
 * ai-vcs-private.c - running git, and touching files without leaving the tree
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything here blocks and belongs on a worker thread.
 */

#include "vcs/ai-vcs-private.h"

#include "core/ai-subprocess-util.h"
#include "harness/ai-work-session.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define ERR_TAIL (16 * 1024)
#define DRAIN_GRACE_US (2 * G_USEC_PER_SEC)

/* ================================================================
 * Processes
 * ================================================================ */

void
ai_vcs_output_clear(AiVcsOutput *self)
{
	g_clear_pointer(&self->data, g_bytes_unref);
	g_clear_pointer(&self->err, g_free);
	self->status = 0;
	self->truncated = FALSE;
}

/* A session of its own: no terminal to prompt on, and one group to kill. */
static void
child_new_session(gpointer data)
{
	(void)data;
	(void)setsid();
}

/*
 * GIT_DIR and friends win over `git -C`, so a program started from inside a
 * git hook would otherwise work on that hook's repository.
 */
static GSubprocessLauncher *
launcher_new(const AiVcsRun *run, GSubprocessFlags flags)
{
	static const gchar *const drop[] = {
		"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR",
		"GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
		"GIT_PREFIX", "GIT_NAMESPACE", "GIT_LITERAL_PATHSPECS",
		"GIT_GLOB_PATHSPECS", "GIT_NOGLOB_PATHSPECS", "GIT_ICASE_PATHSPECS",
		"GIT_EXTERNAL_DIFF", "GIT_DIFF_OPTS", "GIT_TRACE", "GIT_QUARANTINE_PATH",
	};
	GSubprocessLauncher *launcher = g_subprocess_launcher_new(flags);
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(drop); i++)
		g_subprocess_launcher_unsetenv(launcher, drop[i]);
	g_subprocess_launcher_setenv(launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_OPTIONAL_LOCKS", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_ASKPASS", "false", TRUE);
	g_subprocess_launcher_setenv(launcher, "SSH_ASKPASS", "false", TRUE);
	g_subprocess_launcher_setenv(launcher, "SSH_ASKPASS_REQUIRE", "never", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_EDITOR", "false", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_PAGER", "cat", TRUE);
	/* gh, glab and tea: no questions, no colour, no update notice. */
	g_subprocess_launcher_setenv(launcher, "GH_PROMPT_DISABLED", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GH_NO_UPDATE_NOTIFIER", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "NO_PROMPT", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "NO_COLOR", "1", TRUE);
	for (i = 0; run->env != NULL && run->env[i] != NULL; i++)
	{
		const gchar *equals = strchr(run->env[i], '=');
		g_autofree gchar *name = g_strndup(run->env[i], (gsize)(equals - run->env[i]));

		g_subprocess_launcher_setenv(launcher, name, equals + 1, TRUE);
	}
	if (run->cwd != NULL)
		g_subprocess_launcher_set_cwd(launcher, run->cwd);
	g_subprocess_launcher_set_child_setup(launcher, child_new_session, NULL, NULL);
	return launcher;
}

gchar *
ai_vcs_redact(const gchar *text)
{
	static GRegex *pattern = NULL;
	static gsize once = 0;
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);

	if (g_once_init_enter(&once))
	{
		pattern = g_regex_new("([a-zA-Z][a-zA-Z0-9+.-]*://)[^/@\\s]+@", G_REGEX_OPTIMIZE, 0, NULL);
		g_once_init_leave(&once, 1);
	}
	return g_regex_replace(pattern, valid, -1, 0, "\\1", 0, NULL);
}

/*
 * The same categories link_command() in ai-work-session.c gives, and for the
 * same reason: what a connector prints may hold a token.
 */
static void
connector_error(const gchar *program, const gchar *err, GError **error)
{
	g_autofree gchar *lower = g_ascii_strdown(err != NULL ? err : "", -1);
	GIOErrorEnum code = G_IO_ERROR_FAILED;
	const gchar *reason = "connector failed";

	if (strstr(lower, "401") || strstr(lower, "403") || strstr(lower, "auth") ||
	    strstr(lower, "login") || strstr(lower, "permission"))
	{
		code = G_IO_ERROR_PERMISSION_DENIED;
		reason = "authorization failed; authenticate the connector for this host";
	}
	else if (strstr(lower, "404") || strstr(lower, "not found"))
	{
		code = G_IO_ERROR_NOT_FOUND;
		reason = "item not found or not accessible to this account";
	}
	else if (strstr(lower, "409") || strstr(lower, "405") || strstr(lower, "422") ||
	         strstr(lower, "conflict"))
	{
		code = G_IO_ERROR_INVALID_ARGUMENT;
		reason = "the forge refused the request in its current state";
	}
	else if (strstr(lower, "timeout") || strstr(lower, "timed out"))
	{
		code = G_IO_ERROR_TIMED_OUT;
		reason = "network timeout";
	}
	else if (strstr(lower, "resolve") || strstr(lower, "connection") || strstr(lower, "dial tcp") ||
	         strstr(lower, "network") || strstr(lower, "no such host") || strstr(lower, "tls"))
	{
		code = G_IO_ERROR_HOST_UNREACHABLE;
		reason = "network or TLS connection failed";
	}
	g_set_error(error, G_IO_ERROR, code, "%s: %s", program, reason);
}

static void
set_nonblocking(gint fd)
{
	(void)g_unix_set_fd_nonblocking(fd, TRUE, NULL);
}

/*
 * Feeds stdin and drains both pipes with poll(), so neither side can block
 * on a full pipe, output is bounded while it arrives, and a deadline or a
 * cancel is seen within a tenth of a second. A process the child left
 * behind holding a pipe is waited for only DRAIN_GRACE_US.
 */
gboolean
ai_vcs_exec(
	const AiVcsRun       *run,
	const gchar *const   *argv,
	GCancellable         *cancellable,
	AiVcsOutput          *out,
	GError              **error
){
	GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GByteArray) data = g_byte_array_new();
	g_autoptr(GString) err = g_string_new(NULL);
	g_autoptr(GError) local = NULL;
	const guint8 *input = NULL;
	gsize input_len = 0, input_done = 0;
	gsize limit = run->max_output != 0 ? run->max_output : AI_VCS_MAX_OUTPUT;
	gint64 deadline = g_get_monotonic_time() +
		(gint64)(run->timeout_ms != 0 ? run->timeout_ms : AI_VCS_LOCAL_TIMEOUT_MS) * 1000;
	gint64 exited_at = 0;
	gint in_fd = -1, out_fd, err_fd;
	gboolean out_open = TRUE, err_open = TRUE, in_open = FALSE;
	gboolean stopped = FALSE;

	ai_vcs_output_clear(out);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	ai_subprocess_ignore_sigpipe();

	flags |= run->input != NULL ? G_SUBPROCESS_FLAGS_STDIN_PIPE : G_SUBPROCESS_FLAGS_NONE;
	launcher = launcher_new(run, flags);
	child = g_subprocess_launcher_spawnv(launcher, argv, &local);
	if (child == NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Cannot start %s: %s",
		            argv[0], local->message);
		return FALSE;
	}

	out_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child)));
	err_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stderr_pipe(child)));
	set_nonblocking(out_fd);
	set_nonblocking(err_fd);
	if (run->input != NULL)
	{
		input = g_bytes_get_data(run->input, &input_len);
		in_fd = g_unix_output_stream_get_fd(G_UNIX_OUTPUT_STREAM(g_subprocess_get_stdin_pipe(child)));
		set_nonblocking(in_fd);
		in_open = TRUE;
	}

	while (out_open || err_open || in_open)
	{
		struct pollfd fds[3];
		guint8 buffer[65536];
		gint64 now = g_get_monotonic_time();
		gssize n;

		if (g_cancellable_is_cancelled(cancellable))
		{
			ai_subprocess_kill_tree(child, AI_SUBPROCESS_TREE_GRACE_MS);
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
			return FALSE;
		}
		if (now > deadline)
		{
			ai_subprocess_kill_tree(child, AI_SUBPROCESS_TREE_GRACE_MS);
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "%s did not finish in time", argv[0]);
			return FALSE;
		}
		if (g_subprocess_get_identifier(child) == NULL)
		{
			if (exited_at == 0)
				exited_at = now;
			else if (now - exited_at > DRAIN_GRACE_US)
				break;
		}

		fds[0].fd = out_open ? out_fd : -1;
		fds[0].events = POLLIN;
		fds[1].fd = err_open ? err_fd : -1;
		fds[1].events = POLLIN;
		fds[2].fd = in_open ? in_fd : -1;
		fds[2].events = POLLOUT;
		fds[0].revents = fds[1].revents = fds[2].revents = 0;
		if (in_open && input_done == input_len)
		{
			g_output_stream_close(g_subprocess_get_stdin_pipe(child), NULL, NULL);
			in_open = FALSE;
			continue;
		}
		if (poll(fds, 3, 100) <= 0)
			continue;

		if (fds[2].revents != 0)
		{
			n = write(in_fd, input + input_done, MIN(input_len - input_done, sizeof buffer));
			if (n > 0)
				input_done += (gsize)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				input_done = input_len; /* it stopped reading; its exit says why */
		}
		if (fds[0].revents != 0)
		{
			n = read(out_fd, buffer, sizeof buffer);
			if (n > 0)
			{
				gsize room = limit - data->len;

				g_byte_array_append(data, buffer, (guint)MIN((gsize)n, room));
				if ((gsize)n > room)
				{
					stopped = TRUE;
					break;
				}
			}
			else if (n == 0 || (errno != EAGAIN && errno != EINTR))
				out_open = FALSE;
		}
		if (fds[1].revents != 0)
		{
			n = read(err_fd, buffer, sizeof buffer);
			if (n > 0)
			{
				g_string_append_len(err, (const gchar *)buffer, n);
				if (err->len > ERR_TAIL)
					g_string_erase(err, 0, (gssize)(err->len - ERR_TAIL));
			}
			else if (n == 0 || (errno != EAGAIN && errno != EINTR))
				err_open = FALSE;
		}
	}

	if (stopped)
	{
		ai_subprocess_kill_tree(child, AI_SUBPROCESS_TREE_GRACE_MS);
		if ((run->flags & AI_VCS_RUN_TRUNCATE) == 0)
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "%s answered with more than %" G_GSIZE_FORMAT " bytes",
			            argv[0], limit);
			return FALSE;
		}
		out->truncated = TRUE;
	}
	else
	{
		/* Both pipes can close before the program exits. */
		while (g_subprocess_get_identifier(child) != NULL)
		{
			if (g_cancellable_is_cancelled(cancellable) || g_get_monotonic_time() > deadline)
			{
				ai_subprocess_kill_tree(child, AI_SUBPROCESS_TREE_GRACE_MS);
				g_set_error(error, G_IO_ERROR,
				            g_cancellable_is_cancelled(cancellable) ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT,
				            "%s was stopped before it finished", argv[0]);
				return FALSE;
			}
			g_usleep(500);
		}
		g_subprocess_wait(child, NULL, NULL);
		out->status = g_subprocess_get_if_exited(child) ? g_subprocess_get_exit_status(child) : 128;
	}

	out->data = g_byte_array_free_to_bytes(g_steal_pointer(&data));
	out->err = ai_vcs_redact(g_strstrip(err->str));
	if (out->status != 0 && (run->flags & AI_VCS_RUN_ANY_EXIT) == 0)
	{
		if ((run->flags & AI_VCS_RUN_CONNECTOR) != 0)
			connector_error(argv[0], out->err, error);
		else
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
			            *out->err != '\0' ? out->err : "the command failed without saying why");
		return FALSE;
	}
	return TRUE;
}

gboolean
ai_vcs_git(
	const AiVcsRun       *run,
	const gchar *const   *args,
	GCancellable         *cancellable,
	AiVcsOutput          *out,
	GError              **error
){
	/* Hooks that are programs named in the configuration are not in the
	 * hooks directory, so each event is switched off by name: all that the
	 * commands here can set off. A git without such hooks ignores this. */
	static const gchar *const no_hooks[] = {
		"hook.reference-transaction.enabled=false", "hook.post-index-change.enabled=false",
		"hook.post-checkout.enabled=false", "hook.post-merge.enabled=false", "hook.post-rewrite.enabled=false",
		"hook.pre-rebase.enabled=false", "hook.pre-auto-gc.enabled=false",
	};
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	gsize i;

	g_ptr_array_add(argv, (gpointer)"git");
	/* A monitor is a program of the user's and git starts it unasked. */
	g_ptr_array_add(argv, (gpointer)"-c");
	g_ptr_array_add(argv, (gpointer)"core.fsmonitor=false");
	if ((run->flags & AI_VCS_RUN_HOOKS) == 0)
	{
		g_ptr_array_add(argv, (gpointer)"-c");
		g_ptr_array_add(argv, (gpointer)"core.hooksPath=/dev/null");
		for (i = 0; i < G_N_ELEMENTS(no_hooks); i++)
		{
			g_ptr_array_add(argv, (gpointer)"-c");
			g_ptr_array_add(argv, (gpointer)no_hooks[i]);
		}
		/* A file name is a name here, never a pattern. */
		g_ptr_array_add(argv, (gpointer)"--literal-pathspecs");
	}
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);
	return ai_vcs_exec(run, (const gchar *const *)argv->pdata, cancellable, out, error);
}

static gboolean
git_va(const gchar *cwd, GCancellable *cancellable, AiVcsOutput *out, GError **error, va_list args)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	AiVcsRun run = { 0 };
	const gchar *arg;

	while ((arg = va_arg(args, const gchar *)) != NULL)
		g_ptr_array_add(argv, (gpointer)arg);
	g_ptr_array_add(argv, NULL);
	run.cwd = cwd;
	return ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, out, error);
}

gchar *
ai_vcs_git_line(const gchar *cwd, GCancellable *cancellable, GError **error, ...)
{
	g_auto(AiVcsOutput) out = { 0 };
	const gchar *data;
	gsize length;
	gboolean ok;
	va_list args;

	va_start(args, error);
	ok = git_va(cwd, cancellable, &out, error, args);
	va_end(args);
	if (!ok)
		return NULL;
	data = g_bytes_get_data(out.data, &length);
	if (length > 0 && data[length - 1] == '\n')
		length--;
	return g_strndup(data != NULL ? data : "", length);
}

gboolean
ai_vcs_git_ok(const gchar *cwd, GCancellable *cancellable, ...)
{
	g_auto(AiVcsOutput) out = { 0 };
	gboolean ok;
	va_list args;

	va_start(args, cancellable);
	ok = git_va(cwd, cancellable, &out, NULL, args);
	va_end(args);
	return ok;
}

gchar *
ai_vcs_bytes_text(GBytes *data)
{
	gsize length;
	const gchar *text = g_bytes_get_data(data, &length);

	return g_strndup(text != NULL ? text : "", length);
}

GPtrArray *
ai_vcs_split_nul(GBytes *data)
{
	GPtrArray *pieces = g_ptr_array_new_with_free_func(g_free);
	gsize length;
	const gchar *p = g_bytes_get_data(data, &length);
	const gchar *end = p + length;

	while (p != NULL && p < end)
	{
		const gchar *stop = memchr(p, '\0', (gsize)(end - p));

		if (stop == NULL)
			stop = end;
		g_ptr_array_add(pieces, g_strndup(p, (gsize)(stop - p)));
		p = stop + 1;
	}
	return pieces;
}

/* ================================================================
 * Repositories
 * ================================================================ */

void
ai_vcs_repo_free(AiVcsRepo *self)
{
	g_free(self->root);
	g_free(self->git_dir);
	g_free(self->common_dir);
	g_free(self->private_dir);
	g_free(self);
}

static gchar *
physical_path(gchar *path)
{
	gchar *real = realpath(path, NULL);

	if (real == NULL)
		return path;
	g_free(path);
	path = g_strdup(real);
	free(real);
	return path;
}

AiVcsRepo *
ai_vcs_repo_open(const gchar *directory, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) self = g_new0(AiVcsRepo, 1);
	g_autofree gchar *common = NULL;
	g_autofree gchar *format = NULL;
	g_autofree gchar *own_git_dir = NULL;
	g_autoptr(GError) local = NULL;

	if (directory == NULL || !g_file_test(directory, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not a directory",
		            directory != NULL ? directory : "(none)");
		return NULL;
	}
	self->root = ai_vcs_git_line(directory, cancellable, &local, "rev-parse", "--show-toplevel", NULL);
	if (self->root == NULL)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_FAILED))
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is not in a git worktree: %s",
			            directory, local->message);
		else
			g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	self->root = physical_path(self->root);
	self->git_dir = ai_vcs_git_line(self->root, cancellable, error, "rev-parse", "--absolute-git-dir", NULL);
	if (self->git_dir == NULL)
		return NULL;
	/* core.worktree can name any directory, another repository among them. */
	own_git_dir = ai_vcs_git_line(directory, cancellable, error, "rev-parse", "--absolute-git-dir", NULL);
	if (own_git_dir == NULL)
		return NULL;
	if (!g_str_equal(own_git_dir, self->git_dir))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The worktree of %s is set to %s, which is another repository",
		            directory, self->root);
		return NULL;
	}
	common = ai_vcs_git_line(self->root, cancellable, error, "rev-parse", "--git-common-dir", NULL);
	if (common == NULL)
		return NULL;
	self->common_dir = physical_path(g_canonicalize_filename(common, self->root));
	self->private_dir = g_build_filename(self->git_dir, "ai-glib", NULL);
	format = ai_vcs_git_line(self->root, cancellable, NULL, "rev-parse", "--show-object-format", NULL);
	self->sha256 = g_strcmp0(format, "sha256") == 0;
	return g_steal_pointer(&self);
}

const gchar *
ai_vcs_repo_zero_oid(AiVcsRepo *self)
{
	static const gchar zeros[] = "0000000000000000000000000000000000000000000000000000000000000000";

	return self->sha256 ? zeros : zeros + 24;
}

gboolean
ai_vcs_oid_is_valid(const gchar *oid)
{
	gsize i;

	if (oid == NULL)
		return FALSE;
	for (i = 0; oid[i] != '\0'; i++)
		if (!g_ascii_isxdigit(oid[i]))
			return FALSE;
	return i == 40 || i == 64;
}

static GBytes *
join_lines(GPtrArray *lines)
{
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; i < lines->len; i++)
	{
		g_string_append(text, g_ptr_array_index(lines, i));
		g_string_append_c(text, '\n');
	}
	return g_string_free_to_bytes(text);
}

/* `git replace` shows one object in place of another. What was stored under
 * an id is what is wanted here. */
static const gchar *const no_replace[] = { "GIT_NO_REPLACE_OBJECTS=1", NULL };

/* An object that is missing, or larger than @max_each, is NULL. */
GPtrArray *
ai_vcs_repo_read_objects(
	AiVcsRepo     *self,
	GPtrArray     *oids,
	gsize          max_each,
	GCancellable  *cancellable,
	GError       **error
){
	const gchar *args[] = { "cat-file", "--batch", NULL };
	g_autoptr(GPtrArray) result = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	g_autoptr(GArray) sizes = NULL;
	g_autoptr(GPtrArray) wanted = g_ptr_array_new();
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	const gchar *p, *end;
	gsize length, total = 1024;
	guint i;

	if (oids->len == 0)
		return g_steal_pointer(&result);
	/* Sizes first: an object is never read just to find it is too big. */
	sizes = ai_vcs_repo_object_sizes(self, oids, cancellable, error);
	if (sizes == NULL)
		return NULL;
	for (i = 0; i < sizes->len; i++)
	{
		gint64 size = g_array_index(sizes, gint64, i);

		if (size > (gint64)max_each)
			size = -1;
		else
			total += (gsize)MAX(size, 0);
		total += 128;
		g_ptr_array_add(wanted, size < 0 ? (gpointer)ai_vcs_repo_zero_oid(self) : g_ptr_array_index(oids, i));
	}
	input = join_lines(wanted);
	run.cwd = self->root;
	run.env = no_replace;
	run.input = input;
	run.max_output = total;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;

	p = g_bytes_get_data(out.data, &length);
	end = p + length;
	for (i = 0; i < oids->len; i++)
	{
		const gchar *line = p != NULL && p < end ? memchr(p, '\n', (gsize)(end - p)) : NULL;
		g_autofree gchar *header = NULL;
		const gchar *space;
		guint64 size;

		if (line == NULL)
			goto broken;
		header = g_strndup(p, (gsize)(line - p));
		p = line + 1;
		if (g_str_has_suffix(header, " missing"))
		{
			g_ptr_array_add(result, NULL);
			continue;
		}
		space = strrchr(header, ' ');
		if (space == NULL)
			goto broken;
		size = g_ascii_strtoull(space + 1, NULL, 10);
		if (size + 1 > (guint64)(end - p))
			goto broken;
		g_ptr_array_add(result, g_bytes_new(p, (gsize)size));
		p += size + 1;
	}
	return g_steal_pointer(&result);
broken:
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "git cat-file gave an incomplete answer");
	return NULL;
}

GArray *
ai_vcs_repo_object_sizes(
	AiVcsRepo     *self,
	GPtrArray     *oids,
	GCancellable  *cancellable,
	GError       **error
){
	const gchar *args[] = { "cat-file", "--batch-check=%(objectsize)", NULL };
	g_autoptr(GArray) sizes = g_array_new(FALSE, FALSE, sizeof(gint64));
	g_autoptr(GBytes) input = join_lines(oids);
	g_auto(AiVcsOutput) out = { 0 };
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *text = NULL;
	AiVcsRun run = { 0 };
	guint i;

	if (oids->len == 0)
		return g_steal_pointer(&sizes);
	run.cwd = self->root;
	run.env = no_replace;
	run.input = input;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	text = ai_vcs_bytes_text(out.data);
	lines = g_strsplit(text, "\n", -1);
	if (g_strv_length(lines) < oids->len)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "git cat-file gave an incomplete answer");
		return NULL;
	}
	for (i = 0; i < oids->len; i++)
	{
		gint64 size = g_ascii_isdigit(lines[i][0]) && !g_str_has_suffix(lines[i], " missing")
			? g_ascii_strtoll(lines[i], NULL, 10) : -1;

		g_array_append_val(sizes, size);
	}
	return g_steal_pointer(&sizes);
}

/*
 * What a branch is usually compared with: the remote's default branch, then
 * a local main or master.
 */
gchar *
ai_vcs_default_base(AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	static const gchar *const names[] = { "origin/main", "origin/master", "main", "master" };
	gchar *name = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet",
	                              "--abbrev-ref", "origin/HEAD", NULL);
	guint i;

	if (name != NULL && *name != '\0' && !g_str_equal(name, "origin/HEAD"))
		return name;
	g_free(name);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (ai_vcs_git_ok(repo->root, cancellable, "rev-parse", "--verify", "--quiet", names[i], NULL))
			return g_strdup(names[i]);
	if (!g_cancellable_set_error_if_cancelled(cancellable, error))
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                    "No main branch was found to compare with; name one");
	return NULL;
}

gchar *
ai_vcs_find_root(const gchar *directory)
{
	g_autofree gchar *path = physical_path(g_strdup(directory));

	while (path != NULL)
	{
		g_autofree gchar *dot = g_build_filename(path, ".git", NULL);
		gchar *parent;

		if (g_file_test(dot, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&path);
		parent = g_path_get_dirname(path);
		if (g_str_equal(parent, path) || g_str_equal(parent, "."))
		{
			g_free(parent);
			return NULL;
		}
		g_free(path);
		path = parent;
	}
	return NULL;
}

gint
ai_vcs_repo_lock(AiVcsRepo *self, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_build_filename(self->private_dir, "lock", NULL);
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	gint fd;

	if (g_mkdir_with_parents(self->private_dir, 0700) != 0 ||
	    (fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot lock %s: %s", path, g_strerror(errno));
		return -1;
	}
	while (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		if (g_cancellable_set_error_if_cancelled(cancellable, error))
		{
			close(fd);
			return -1;
		}
		if (g_get_monotonic_time() > deadline)
		{
			close(fd);
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
			                    "Another ai-glib process is working on this worktree's checkpoints");
			return -1;
		}
		g_usleep(20 * 1000);
	}
	return fd;
}

void
ai_vcs_unlock(gint fd)
{
	if (fd >= 0)
		close(fd);
}

GPtrArray *
ai_vcs_live_sessions(const gchar *registry, const gchar *root, const gchar *own_id)
{
	g_autofree gchar *fallback = registry == NULL ? ai_work_session_default_directory() : NULL;
	g_autolist(AiWorkSession) rows = ai_work_session_list(registry != NULL ? registry : fallback, NULL);
	GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
	GList *l;

	for (l = rows; l != NULL; l = l->next)
	{
		AiWorkSession *row = l->data;
		const gchar *id = ai_work_session_get_id(row);
		g_autofree gchar *found = NULL;

		if (g_strcmp0(id, own_id) == 0 ||
		    g_strcmp0(ai_work_session_get_field(row, "status"), "DISCONNECTED") == 0)
			continue;
		found = ai_vcs_find_root(ai_work_session_get_field(row, "directory"));
		if (g_strcmp0(found, root) == 0)
			g_ptr_array_add(ids, g_strdup(id));
	}
	return ids;
}

/* ================================================================
 * Files beneath a root
 * ================================================================ */

gboolean
ai_vcs_path_is_safe(const gchar *path)
{
	g_auto(GStrv) parts = NULL;
	guint i;

	if (path == NULL || *path == '\0' || *path == '/')
		return FALSE;
	parts = g_strsplit(path, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
		if (*parts[i] == '\0' || g_str_equal(parts[i], ".") || g_str_equal(parts[i], "..") ||
		    g_ascii_strcasecmp(parts[i], ".git") == 0)
			return FALSE;
	return TRUE;
}

gint
ai_vcs_open_parent(
	gint           root_fd,
	const gchar   *path,
	gboolean       create,
	gchar        **leaf,
	GError       **error
){
	g_auto(GStrv) parts = NULL;
	gint fd, next;
	guint i;

	if (!ai_vcs_path_is_safe(path))
	{
		g_autofree gchar *shown = ai_vcs_display_path(path);

		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "%s is not a path inside the worktree", shown);
		return -1;
	}
	parts = g_strsplit(path, "/", -1);
	fd = fcntl(root_fd, F_DUPFD_CLOEXEC, 3);
	for (i = 0; fd >= 0 && parts[i + 1] != NULL; i++)
	{
		next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (next < 0 && errno == ENOENT && create &&
		    (mkdirat(fd, parts[i], 0777) == 0 || errno == EEXIST))
			next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (next < 0)
		{
			gint saved = errno;

			close(fd);
			errno = saved;
			fd = -1;
			break;
		}
		close(fd);
		fd = next;
	}
	if (fd < 0)
	{
		gint saved = errno;
		g_autofree gchar *shown = ai_vcs_display_path(path);

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "Cannot open the directory of %s: %s",
		            shown, g_strerror(saved));
		return -1;
	}
	*leaf = g_strdup(parts[i]);
	return fd;
}

gchar *
ai_vcs_hash_at(gint dir_fd, const gchar *leaf, gboolean sha256, struct stat *st)
{
	g_autoptr(GChecksum) sum = g_checksum_new(sha256 ? G_CHECKSUM_SHA256 : G_CHECKSUM_SHA1);
	g_autofree gchar *header = NULL;
	g_autofree gchar *buffer = g_malloc(65536);
	gint64 total = 0;
	gint fd;

	if (fstatat(dir_fd, leaf, st, AT_SYMLINK_NOFOLLOW) != 0)
		return NULL;
	if (S_ISLNK(st->st_mode))
	{
		gssize n = readlinkat(dir_fd, leaf, buffer, 65536);

		if (n < 0)
			return NULL;
		header = g_strdup_printf("blob %" G_GSSIZE_FORMAT, n);
		g_checksum_update(sum, (const guchar *)header, (gssize)strlen(header) + 1);
		g_checksum_update(sum, (const guchar *)buffer, n);
		return g_strdup(g_checksum_get_string(sum));
	}
	if (!S_ISREG(st->st_mode))
		return NULL;
	fd = openat(dir_fd, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0 || fstat(fd, st) != 0 || !S_ISREG(st->st_mode))
	{
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	header = g_strdup_printf("blob %" G_GINT64_FORMAT, (gint64)st->st_size);
	g_checksum_update(sum, (const guchar *)header, (gssize)strlen(header) + 1);
	while (TRUE)
	{
		gssize n = read(fd, buffer, 65536);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
		{
			close(fd);
			return NULL;
		}
		if (n == 0)
			break;
		total += n;
		g_checksum_update(sum, (const guchar *)buffer, n);
	}
	close(fd);
	/* It grew or shrank while it was read: the id would be of neither. */
	if (total != (gint64)st->st_size)
		return NULL;
	return g_strdup(g_checksum_get_string(sum));
}

GBytes *
ai_vcs_read_regular(gint dir_fd, const gchar *name, gsize max, GError **error)
{
	g_autofree guint8 *buffer = NULL;
	struct stat st;
	gsize total = 0;
	gint fd = openat(dir_fd, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
	gint saved = errno;

	if (fd < 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved), "Cannot read %s: %s", name, g_strerror(saved));
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (guint64)st.st_size > max)
	{
		close(fd);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		            "Cannot read %s: not a regular file of at most %" G_GSIZE_FORMAT " bytes", name, max);
		return NULL;
	}
	/* One byte of room shows a file that grew since fstat(). */
	buffer = g_malloc((gsize)st.st_size + 1);
	while (total < (gsize)st.st_size + 1)
	{
		gssize n = read(fd, buffer + total, (gsize)st.st_size + 1 - total);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		total += (gsize)n;
	}
	close(fd);
	if (total > max)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Cannot read %s: it is too large", name);
		return NULL;
	}
	return g_bytes_new_take(g_steal_pointer(&buffer), total);
}

gchar *
ai_vcs_escape_path(const gchar *path)
{
	return g_uri_escape_string(path, "/ +=@,:;!$&'()*", FALSE);
}

gchar *
ai_vcs_unescape_path(const gchar *text)
{
	g_autoptr(GBytes) bytes = NULL;
	gsize length;
	const gchar *data;

	if (text == NULL)
		return NULL;
	bytes = g_uri_unescape_bytes(text, -1, NULL, NULL);
	if (bytes == NULL)
		return NULL;
	data = g_bytes_get_data(bytes, &length);
	if (length == 0 || memchr(data, '\0', length) != NULL)
		return NULL;
	return g_strndup(data, length);
}

gchar *
ai_vcs_display_path(const gchar *path)
{
	g_autofree gchar *valid = g_utf8_make_valid(path != NULL ? path : "", -1);
	GString *shown = g_string_new(NULL);
	const gchar *p;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '\n')
			g_string_append(shown, "\\n");
		else if (c == '\t')
			g_string_append(shown, "\\t");
		else if (c < 32 || (c >= 127 && c < 160) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) ||
		         c == 0x061c || c == 0x200e || c == 0x200f || c == 0x2028 || c == 0x2029)
			g_string_append_printf(shown, "\\x{%x}", c);
		else
			g_string_append_unichar(shown, c);
	}
	return g_string_free(shown, FALSE);
}

gchar *
ai_vcs_state_dir(const gchar *override, const gchar *leaf)
{
	return override != NULL ? g_strdup(override) :
		g_build_filename(g_get_user_state_dir(), "ai-glib", leaf, NULL);
}

gchar *
ai_vcs_ref_component(const gchar *session)
{
	g_autofree gchar *hash = NULL;
	const gchar *p;
	gsize length = session != NULL ? strlen(session) : 0;

	for (p = session; length > 0 && length <= 128 && *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			break;
	if (length > 0 && length <= 128 && *p == '\0' && *session != '-')
		return g_strdup(session);
	hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, session != NULL ? session : "", -1);
	hash[40] = '\0';
	return g_strconcat("h_", hash, NULL);
}

/* ================================================================
 * Blocking functions as async ones
 * ================================================================ */

typedef struct
{
	AiVcsFunc       func;
	gpointer        data;
	GDestroyNotify  data_free;
	GDestroyNotify  result_free;
} Job;

static void
job_free(gpointer data)
{
	Job *job = data;

	if (job->data_free != NULL)
		job->data_free(job->data);
	g_free(job);
}

static void
job_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Job *job = data;
	GError *error = NULL;
	gpointer result = job->func(source, job->data, cancellable, &error);

	if (result == NULL)
	{
		if (error == NULL)
			error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "The operation failed");
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, result, job->result_free);
}

void
ai_vcs_run_async(
	gpointer             source,
	gpointer             tag,
	AiVcsFunc            func,
	gpointer             data,
	GDestroyNotify       data_free,
	GDestroyNotify       result_free,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(source, cancellable, callback, user_data);
	Job *job = g_new0(Job, 1);

	job->func = func;
	job->data = data;
	job->data_free = data_free;
	job->result_free = result_free;
	g_task_set_source_tag(task, tag);
	g_task_set_task_data(task, job, job_free);
	/* What was done is reported even when a cancel came too late to stop it. */
	g_task_set_check_cancellable(task, FALSE);
	g_task_run_in_thread(task, job_thread);
}

gpointer
ai_vcs_run_finish(
	gpointer       source,
	gpointer       tag,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, source), NULL);
	g_return_val_if_fail(g_async_result_is_tagged(result, tag), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

gpointer
ai_vcs_result_data(GAsyncResult *result)
{
	return ((Job *)g_task_get_task_data(G_TASK(result)))->data;
}

AiVcsList *
ai_vcs_list_new(GList *list)
{
	AiVcsList *self = g_new0(AiVcsList, 1);

	self->list = list;
	return self;
}

void
ai_vcs_list_free_objects(gpointer data)
{
	AiVcsList *self = data;

	g_list_free_full(self->list, g_object_unref);
	g_free(self);
}

GList *
ai_vcs_list_steal(AiVcsList *self)
{
	GList *list;

	if (self == NULL)
		return NULL;
	list = self->list;
	g_free(self);
	return list;
}
