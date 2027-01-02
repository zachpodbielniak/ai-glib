/*
 * ai-project-run.c - A project's own scripts, run to their end
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * What .ai-glib.yaml marks to run when a worktree is made or a session is
 * settled.  ai_project_file_spawn() starts each, so nothing runs that the
 * person has not approved as it is now: an unapproved one is an answer
 * (AI_PROJECT_RUN_WAITING) and not an error, because the worktree is there
 * and can be worked in, and somebody has to be told.
 *
 * The scripts run one after another, in the order of the file, each whatever
 * became of the one before: a file whose steps need each other has one
 * script for them.
 */

#include "vcs/ai-project-run.h"
#include "vcs/ai-vcs-private.h"

#include "core/ai-subprocess-util.h"

#include <errno.h>
#include <gio/gunixinputstream.h>
#include <glib-unix.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

/* The end of what it printed: that is where the reason for a failure is. */
#define OUTPUT_TAIL (64 * 1024)
/* A daemon a script leaves behind holds its output open for ever. */
#define DRAIN_GRACE_US (G_USEC_PER_SEC / 2)

struct _AiProjectRun
{
	GObject             parent_instance;
	AiProjectFile      *file;
	AiProjectScript    *script;
	AiProjectRunState   state;
	gint                status;
	gchar              *output;
	gboolean            truncated;
	gchar              *why;
	guint               timeout;
};
/**
 * AiProjectRun:
 *
 * What became of one of a project's scripts.
 *
 * Since: 0.33.0
 */
G_DEFINE_TYPE(AiProjectRun, ai_project_run, G_TYPE_OBJECT)

static void
ai_project_run_finalize(GObject *object)
{
	AiProjectRun *self = AI_PROJECT_RUN(object);

	g_clear_object(&self->file);
	g_clear_object(&self->script);
	g_free(self->output);
	g_free(self->why);
	G_OBJECT_CLASS(ai_project_run_parent_class)->finalize(object);
}

static void
ai_project_run_class_init(AiProjectRunClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_project_run_finalize;
}

static void
ai_project_run_init(AiProjectRun *self)
{
	self->status = -1;
}

/**
 * ai_project_run_get_file:
 * @self: a run
 *
 * The file the script is in, as it is in the directory it ran in. Approve a
 * waiting script with this one: ai_project_file_approve().
 *
 * Returns: (transfer none): the project file
 *
 * Since: 0.33.0
 */
AiProjectFile *
ai_project_run_get_file(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), NULL);
	return self->file;
}

/**
 * ai_project_run_get_script:
 * @self: a run
 *
 * Returns: (transfer none): the script
 *
 * Since: 0.33.0
 */
AiProjectScript *
ai_project_run_get_script(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), NULL);
	return self->script;
}

/**
 * ai_project_run_get_state:
 * @self: a run
 *
 * Returns: what became of it
 *
 * Since: 0.33.0
 */
AiProjectRunState
ai_project_run_get_state(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), AI_PROJECT_RUN_FAILED);
	return self->state;
}

/**
 * ai_project_run_get_exit_status:
 * @self: a run
 *
 * Returns: its exit status; -1 when it was not started or did not exit by
 *   itself
 *
 * Since: 0.33.0
 */
gint
ai_project_run_get_exit_status(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), -1);
	return self->status;
}

/**
 * ai_project_run_get_output:
 * @self: a run
 *
 * What it printed, standard error included, or the last 64 KiB of that. It
 * is valid UTF-8 and nothing more: a program that draws on a terminal draws
 * in here too.
 *
 * Returns: (transfer none): the text, "" for none
 *
 * Since: 0.33.0
 */
const gchar *
ai_project_run_get_output(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), "");
	return self->output != NULL ? self->output : "";
}

/**
 * ai_project_run_get_is_truncated:
 * @self: a run
 *
 * Returns: whether it had printed more than ai_project_run_get_output() has
 *
 * Since: 0.33.0
 */
gboolean
ai_project_run_get_is_truncated(AiProjectRun *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), FALSE);
	return self->truncated;
}

/* The last line with something on it, for a sentence. */
static gchar *
last_line(const gchar *text)
{
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	for (i = g_strv_length(lines); i > 0; i--)
	{
		g_autofree gchar *shown = ai_vcs_display_path(g_strstrip(lines[i - 1]));

		if (*shown == '\0')
			continue;
		if (g_utf8_strlen(shown, -1) > 160)
			*g_utf8_offset_to_pointer(shown, 160) = '\0';
		return g_steal_pointer(&shown);
	}
	return NULL;
}

/**
 * ai_project_run_dup_summary:
 * @self: a run
 *
 * Returns: (transfer full): one sentence for a person: what ran and how it
 *   ended, the command when it waits for them, and the last thing it said
 *   when it failed
 *
 * Since: 0.33.0
 */
gchar *
ai_project_run_dup_summary(AiProjectRun *self)
{
	g_autofree gchar *line = NULL;
	g_autofree gchar *said = NULL;
	const gchar *name;

	g_return_val_if_fail(AI_IS_PROJECT_RUN(self), NULL);
	name = ai_project_script_get_name(self->script);
	said = last_line(ai_project_run_get_output(self));
	switch (self->state)
	{
		case AI_PROJECT_RUN_DONE:
			return g_strdup_printf("The script '%s' ran", name);
		case AI_PROJECT_RUN_WAITING:
			line = ai_project_script_dup_command_line(self->script);
			return g_strdup_printf("The script '%s' waits for your approval and did not run: %s", name, line);
		case AI_PROJECT_RUN_TIMED_OUT:
			return g_strdup_printf("The script '%s' was stopped after %u seconds%s%s", name, self->timeout,
			                       said != NULL ? "; the last it said: " : "", said != NULL ? said : "");
		case AI_PROJECT_RUN_CANCELLED:
			return g_strdup_printf("The script '%s' was cancelled", name);
		case AI_PROJECT_RUN_FAILED:
		default:
			if (self->why != NULL)
				return g_strdup_printf("The script '%s' failed: %s", name, self->why);
			return g_strdup_printf("The script '%s' failed with status %d%s%s", name, self->status,
			                       said != NULL ? ": " : "", said != NULL ? said : "");
	}
}

/**
 * ai_project_runs_dup_notice:
 * @runs: (element-type AiProjectRun) (nullable): what
 *   ai_project_run_event() answered
 *
 * Returns: (transfer full) (nullable): what a person has to be told of them,
 *   one line for each that did not simply run; %NULL when all did
 *
 * Since: 0.33.0
 */
gchar *
ai_project_runs_dup_notice(GList *runs)
{
	g_autoptr(GString) text = g_string_new(NULL);
	GList *l;

	for (l = runs; l != NULL; l = l->next)
	{
		g_autofree gchar *summary = NULL;

		if (ai_project_run_get_state(l->data) == AI_PROJECT_RUN_DONE)
			continue;
		summary = ai_project_run_dup_summary(l->data);
		g_string_append_printf(text, "%s%s", text->len > 0 ? "\n" : "", summary);
	}
	return text->len > 0 ? g_string_free(g_steal_pointer(&text), FALSE) : NULL;
}

/* ---- running ------------------------------------------------------- */

/* Reads until it has exited, its time is up or a cancel; keeps the end. */
static void
follow(AiProjectRun *self, GSubprocess *child, GCancellable *cancellable)
{
	g_autoptr(GByteArray) data = g_byte_array_new();
	g_autofree gchar *text = NULL;
	gint64 deadline = g_get_monotonic_time() + (gint64)self->timeout * G_USEC_PER_SEC;
	gint64 exited_at = 0;
	gint fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(child)));
	gboolean open = TRUE;

	(void)g_unix_set_fd_nonblocking(fd, TRUE, NULL);
	self->state = AI_PROJECT_RUN_DONE;
	while (open || g_subprocess_get_identifier(child) != NULL)
	{
		struct pollfd poller;
		guint8 buffer[16384];
		gint64 now = g_get_monotonic_time();
		gssize n;

		if (g_subprocess_get_identifier(child) == NULL)
		{
			if (exited_at == 0)
				exited_at = now;
			else if (now - exited_at > DRAIN_GRACE_US)
				break;
		}
		else if (g_cancellable_is_cancelled(cancellable) || now > deadline)
		{
			self->state = now > deadline ? AI_PROJECT_RUN_TIMED_OUT : AI_PROJECT_RUN_CANCELLED;
			ai_subprocess_kill_tree(child, AI_SUBPROCESS_TREE_GRACE_MS);
			break;
		}
		poller.fd = open ? fd : -1;
		poller.events = POLLIN;
		poller.revents = 0;
		if (poll(&poller, 1, open ? 100 : 20) <= 0)
			continue;
		n = read(fd, buffer, sizeof buffer);
		if (n > 0)
		{
			g_byte_array_append(data, buffer, (guint)n);
			if (data->len > OUTPUT_TAIL)
			{
				g_byte_array_remove_range(data, 0, data->len - OUTPUT_TAIL);
				self->truncated = TRUE;
			}
		}
		else if (n == 0 || (errno != EAGAIN && errno != EINTR))
			open = FALSE;
	}
	text = g_utf8_make_valid(data->len > 0 ? (const gchar *)data->data : "", data->len);
	self->output = ai_vcs_redact(text);
	if (self->state != AI_PROJECT_RUN_DONE)
		return;
	g_subprocess_wait(child, NULL, NULL);
	if (g_subprocess_get_if_exited(child))
		self->status = g_subprocess_get_exit_status(child);
	else
		self->why = g_strdup_printf("signal %d ended it", g_subprocess_get_term_sig(child));
	if (self->status != 0)
		self->state = AI_PROJECT_RUN_FAILED;
}

/**
 * ai_project_run_script:
 * @file: a project file
 * @script: one of its scripts
 * @timeout: how many seconds it has; 0 for 600
 * @cancellable: (nullable): stops it
 *
 * Runs one script to its end, if it is still exactly what was approved:
 * what a person does by approving a script that waited. Blocks.
 *
 * Returns: (transfer full): what became of it
 *
 * Since: 0.33.0
 */
AiProjectRun *
ai_project_run_script(AiProjectFile *file, AiProjectScript *script, guint timeout, GCancellable *cancellable)
{
	AiProjectRun *self;
	g_autoptr(GSubprocess) child = NULL;
	g_autoptr(GError) error = NULL;

	g_return_val_if_fail(AI_IS_PROJECT_FILE(file), NULL);
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(script), NULL);
	self = g_object_new(AI_TYPE_PROJECT_RUN, NULL);
	self->file = g_object_ref(file);
	self->script = g_object_ref(script);
	self->timeout = timeout != 0 ? timeout : AI_PROJECT_RUN_TIMEOUT;
	child = ai_project_file_spawn(file, script, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE,
	                              cancellable, &error);
	if (child != NULL)
	{
		follow(self, child, cancellable);
		return self;
	}
	self->state = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ? AI_PROJECT_RUN_WAITING :
		g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? AI_PROJECT_RUN_CANCELLED : AI_PROJECT_RUN_FAILED;
	self->why = g_strdup(error->message);
	return self;
}

/**
 * ai_project_run_event:
 * @directory: (type filename): a directory of the worktree that was made, or
 *   the one the settled session works in
 * @event: what happened
 * @timeout: how many seconds each script has; 0 for 600
 * @cancellable: (nullable): stops the one that runs, and starts no other
 * @error: return location for an error
 *
 * Runs the scripts of the project file in @directory that are marked for
 * @event, each only if the person has approved exactly that command, and
 * says of every one what became of it. Whoever makes a worktree calls
 * ai_project_worktree_create(), which does this; whoever settles a session
 * calls it with %AI_PROJECT_EVENT_SETTLED. Tell the person what
 * ai_project_runs_dup_notice() says. Blocks.
 *
 * Returns: (transfer full) (element-type AiProjectRun) (nullable): one for
 *   each, in the order of the file. %NULL without @error when there is no
 *   project file or nothing in it is marked; %NULL with @error when the file
 *   is not valid, and then nothing ran
 *
 * Since: 0.33.0
 */
GList *
ai_project_run_event(const gchar *directory, AiProjectEvent event, guint timeout, GCancellable *cancellable,
                     GError **error)
{
	g_autoptr(AiProjectFile) file = NULL;
	g_autoptr(GError) local = NULL;
	GList *runs = NULL;
	guint i;

	g_return_val_if_fail(directory != NULL, NULL);
	file = ai_project_file_load(directory, cancellable, &local);
	if (file == NULL)
	{
		if (!g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			g_propagate_prefixed_error(error, g_steal_pointer(&local), "%s: ", AI_PROJECT_FILE_NAME);
		return NULL;
	}
	for (i = 0; i < ai_project_file_get_n_scripts(file); i++)
	{
		AiProjectScript *script = ai_project_file_get_script(file, i);

		if (event == AI_PROJECT_EVENT_SETTLED ? ai_project_script_get_run_on_settle(script)
		                                      : ai_project_script_get_run_on_worktree_create(script))
			runs = g_list_prepend(runs, ai_project_run_script(file, script, timeout, cancellable));
	}
	return g_list_reverse(runs);
}

/* ================================================================
 * Async
 * ================================================================ */

typedef struct
{
	gchar            *directory;
	AiProjectEvent    event;
	AiProjectFile    *file;
	AiProjectScript  *script;
	guint             timeout;
} RunJob;

static void
run_job_free(gpointer data)
{
	RunJob *job = data;

	g_free(job->directory);
	g_clear_object(&job->file);
	g_clear_object(&job->script);
	g_free(job);
}

static gpointer
do_script(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	RunJob *job = data;

	(void)source;
	(void)error;
	return ai_project_run_script(job->file, job->script, job->timeout, cancellable);
}

/**
 * ai_project_run_script_async:
 * @file: a project file
 * @script: one of its scripts
 * @timeout: how many seconds it has; 0 for 600
 * @cancellable: (nullable): stops it
 * @callback: (scope async): called when it has ended
 * @user_data: data for @callback
 *
 * ai_project_run_script() on a worker.
 *
 * Since: 0.33.0
 */
void
ai_project_run_script_async(AiProjectFile *file, AiProjectScript *script, guint timeout, GCancellable *cancellable,
                            GAsyncReadyCallback callback, gpointer user_data)
{
	RunJob *job;

	g_return_if_fail(AI_IS_PROJECT_FILE(file));
	g_return_if_fail(AI_IS_PROJECT_SCRIPT(script));
	job = g_new0(RunJob, 1);
	job->file = g_object_ref(file);
	job->script = g_object_ref(script);
	job->timeout = timeout;
	ai_vcs_run_async(NULL, ai_project_run_script_async, do_script, job, run_job_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_project_run_script_finish:
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what became of it
 *
 * Since: 0.33.0
 */
AiProjectRun *
ai_project_run_script_finish(GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(NULL, ai_project_run_script_async, result, error);
}

static gpointer
do_event(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	RunJob *job = data;
	GError *local = NULL;
	GList *runs = ai_project_run_event(job->directory, job->event, job->timeout, cancellable, &local);

	(void)source;
	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(runs);
}

/**
 * ai_project_run_event_async:
 * @directory: (type filename): where it happened
 * @event: what happened
 * @timeout: how many seconds each script has; 0 for 600
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when all have ended
 * @user_data: data for @callback
 *
 * ai_project_run_event() on a worker.
 *
 * Since: 0.33.0
 */
void
ai_project_run_event_async(const gchar *directory, AiProjectEvent event, guint timeout, GCancellable *cancellable,
                           GAsyncReadyCallback callback, gpointer user_data)
{
	RunJob *job;

	g_return_if_fail(directory != NULL);
	job = g_new0(RunJob, 1);
	job->directory = g_strdup(directory);
	job->event = event;
	job->timeout = timeout;
	ai_vcs_run_async(NULL, ai_project_run_event_async, do_event, job, run_job_free, ai_vcs_list_free_objects,
	                 cancellable, callback, user_data);
}

/**
 * ai_project_run_event_finish:
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiProjectRun) (nullable): as
 *   ai_project_run_event()
 *
 * Since: 0.33.0
 */
GList *
ai_project_run_event_finish(GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(NULL, ai_project_run_event_async, result, error));
}
