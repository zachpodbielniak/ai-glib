/*
 * ai-ssh-worker.c - Running an agent on another machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One run is `ssh HOST ai -p PROVIDER ...` with the prompt on stdin and
 * the answer on stdout.  The machine has its own ai-glib, its own keys and
 * its own login; nothing of this one's is sent but the prompt.
 *
 * The host is the person's: it is given when the worker is made, checked
 * then, and there is no setter.  What a model decides -- the prompt, the
 * provider's name, the model's name -- travels on stdin or as one quoted
 * word, so none of it can become an option of ssh or a command there.
 */

#include "agent/ai-ssh-worker.h"

#include "agent/ai-agent.h"
#include "agent/ai-agent-private.h"
#include "core/ai-error.h"
#include "core/ai-event.h"
#include "core/ai-subprocess-util.h"

#include <string.h>

#define HOST_MAX     (255)
#define OUTPUT_MAX   (8 * 1024 * 1024)
#define HISTORY_SENT (256 * 1024)

/* ssh's own exit status; anything else is the remote command's. */
#define SSH_FAILED   (255)

struct _AiSshWorker
{
	GObject parent_instance;

	gchar      *host;
	gchar      *directory;      /* there, for an agent that names none */
	gchar      *program;        /* `ai`, there */
	gchar      *ssh_program;    /* `ssh`, here */
	GHashTable *runs;           /* id -> Run */
};

typedef struct
{
	gint           refs;        /* the two readers, the wait, the run */
	AiSshWorker   *worker;      /* owned */
	AiAgent       *agent;       /* owned */
	GTask         *task;        /* owned */
	GSubprocess   *process;     /* owned */
	GCancellable  *cancellable; /* owned: the agent's */
	gulong         cancel_id;
	GMainContext  *context;
	GString       *output;
	GString       *partial;     /* the start of a character cut in two */
	GString       *errors;      /* the end of stderr */
	gboolean       too_long;
	guint          open;        /* of stdout, stderr and the process */
} Run;

static void ssh_worker_iface_init(AiAgentWorkerInterface *iface);
static void run_read(Run *run, GInputStream *stream);

/**
 * AiSshWorker:
 *
 * Runs agents on another machine, over ssh, with the `ai` there.
 */
G_DEFINE_TYPE_WITH_CODE(AiSshWorker, ai_ssh_worker, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_WORKER,
                                              ssh_worker_iface_init))

static Run *
run_ref(Run *run)
{
	g_atomic_int_inc(&run->refs);
	return run;
}

static void
run_unref(gpointer data)
{
	Run *run = data;

	if (!g_atomic_int_dec_and_test(&run->refs)) return;

	g_clear_object(&run->worker);
	g_clear_object(&run->agent);
	g_clear_object(&run->task);
	g_clear_object(&run->process);
	g_clear_object(&run->cancellable);
	g_main_context_unref(run->context);
	g_string_free(run->output, TRUE);
	g_string_free(run->partial, TRUE);
	g_string_free(run->errors, TRUE);
	g_free(run);
}

static void
ai_ssh_worker_finalize(GObject *object)
{
	AiSshWorker *self = AI_SSH_WORKER(object);

	g_free(self->host);
	g_free(self->directory);
	g_free(self->program);
	g_free(self->ssh_program);
	g_clear_pointer(&self->runs, g_hash_table_unref);

	G_OBJECT_CLASS(ai_ssh_worker_parent_class)->finalize(object);
}

static void
ai_ssh_worker_class_init(AiSshWorkerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_ssh_worker_finalize;
}

static void
ai_ssh_worker_init(AiSshWorker *self)
{
	self->program = g_strdup("ai");
	self->ssh_program = g_strdup("ssh");
	/* Borrowed: a run keeps itself alive, and takes itself out. */
	self->runs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/*
 * A name, an address or an alias from ssh_config, with or without a user.
 * Not starting with '-', which ssh would read as an option (the
 * CVE-2017-1000117 family), and nothing a shell or ssh's own %-expansion
 * would look at.
 */
static gboolean
host_is_valid(const gchar *host)
{
	const gchar *p;

	if (host == NULL || host[0] == '\0' || strlen(host) > HOST_MAX ||
	    !(g_ascii_isalnum(host[0]) || host[0] == '_' || host[0] == '['))
		return FALSE;

	for (p = host; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("._-@:[]", *p) == NULL)
			return FALSE;

	/* One user, and not an empty one; and no option after it either. */
	p = strchr(host, '@');
	return p == NULL || (p[1] != '\0' && p[1] != '-' && strchr(p + 1, '@') == NULL);
}

/**
 * ai_ssh_worker_new:
 * @host: where to, as ssh takes it: `buildbox`, `zach@10.0.0.2`, or an
 *   alias from `~/.ssh/config`, which is also where a port or a key goes
 * @error: (out) (optional): return location for a #GError
 *
 * Creates a worker that runs agents on @host with the `ai` installed
 * there.
 *
 * Give this an address the person wrote in their configuration and never
 * one that came from a model or from a file somebody else can write: the
 * prompt is sent to it.  ai_brigade_add_machine() is what lets a model
 * choose between machines, by name.
 *
 * ssh runs in batch mode, so a host that wants a password, or whose key
 * has changed, is an error and not a question.  It forwards neither the
 * agent nor X11 nor any port.
 *
 * Returns: (transfer full) (nullable): a new #AiSshWorker, or %NULL when
 *   @host could not be one
 */
AiSshWorker *
ai_ssh_worker_new(const gchar *host, GError **error)
{
	AiSshWorker *self;

	if (!host_is_valid(host))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a host ssh can be given",
		            host != NULL ? host : "");
		return NULL;
	}

	self = g_object_new(AI_TYPE_SSH_WORKER, NULL);
	self->host = g_strdup(host);
	return self;
}

/**
 * ai_ssh_worker_get_host:
 * @self: an #AiSshWorker
 *
 * Returns: (transfer none): the host
 */
const gchar *
ai_ssh_worker_get_host(AiSshWorker *self)
{
	g_return_val_if_fail(AI_IS_SSH_WORKER(self), NULL);
	return self->host;
}

/**
 * ai_ssh_worker_set_directory:
 * @self: an #AiSshWorker
 * @directory: (nullable): a directory there, or %NULL for the login's own
 *
 * Where an agent works that has no directory of its own.
 */
void
ai_ssh_worker_set_directory(AiSshWorker *self, const gchar *directory)
{
	g_return_if_fail(AI_IS_SSH_WORKER(self));
	g_set_str(&self->directory, directory);
}

/**
 * ai_ssh_worker_set_program:
 * @self: an #AiSshWorker
 * @program: (nullable): `ai` there, when it is not on the PATH a
 *   non-interactive login gets
 *
 * Sets the remote program.
 */
void
ai_ssh_worker_set_program(AiSshWorker *self, const gchar *program)
{
	g_return_if_fail(AI_IS_SSH_WORKER(self));
	g_set_str(&self->program, program != NULL ? program : "ai");
}

/**
 * ai_ssh_worker_set_ssh_program:
 * @self: an #AiSshWorker
 * @program: (nullable): the ssh to run, or %NULL for the one on PATH
 *
 * Sets the local program.
 */
void
ai_ssh_worker_set_ssh_program(AiSshWorker *self, const gchar *program)
{
	g_return_if_fail(AI_IS_SSH_WORKER(self));
	g_set_str(&self->ssh_program, program != NULL ? program : "ssh");
}

/**
 * ai_ssh_worker_build_argv:
 * @self: an #AiSshWorker
 * @agent: an #AiAgent
 *
 * The command a run of @agent would be.  ssh joins its arguments with
 * spaces and hands them to the login shell there, so the remote command is
 * one argument, already quoted for a POSIX shell.  The prompt is not in
 * it.
 *
 * Returns: (transfer full) (array zero-terminated=1): the arguments
 */
gchar **
ai_ssh_worker_build_argv(AiSshWorker *self, AiAgent *agent)
{
	static const gchar * const options[] = {
		"-T",                        /* no terminal: there is nobody at it */
		"-o", "BatchMode=yes",       /* never ask anything */
		"-o", "ForwardAgent=no",
		"-o", "ForwardX11=no",
		"-o", "ClearAllForwardings=yes",
		"-o", "PermitLocalCommand=no",
		/* Use a shared connection there is, but do not start one: its
		 * master would hold our pipes open after the run. */
		"-o", "ControlMaster=no",
		"-o", "ConnectTimeout=15",
		"-o", "ServerAliveInterval=15",  /* a dead link ends the run */
		"-o", "ServerAliveCountMax=4",
		NULL
	};
	g_autoptr(GStrvBuilder) argv = NULL;
	g_autoptr(GString)      remote = NULL;
	g_autofree gchar       *provider = NULL;
	g_autofree gchar       *program = NULL;
	const gchar            *directory;
	const gchar            *model;
	guint                   i;

	g_return_val_if_fail(AI_IS_SSH_WORKER(self), NULL);
	g_return_val_if_fail(AI_IS_AGENT(agent), NULL);

	remote = g_string_new(NULL);
	directory = ai_agent_get_working_directory(agent);
	if (directory == NULL) directory = self->directory;

	if (directory != NULL)
	{
		g_autofree gchar *quoted = g_shell_quote(directory);

		/* A directory that is not there must not mean "here". */
		g_string_append_printf(remote, "cd -- %s && ", quoted);
	}

	program = g_shell_quote(self->program);

	/* --no-expand: the prompt is words, and an @path in it is not a
	 * request to read a file there. */
	g_string_append_printf(remote, "exec %s --stream --no-expand", program);

	provider = ai_agent_dup_provider_name(agent);
	if (provider != NULL)
	{
		g_autofree gchar *word = g_strconcat("--provider=", provider, NULL);
		g_autofree gchar *quoted = g_shell_quote(word);

		g_string_append_printf(remote, " %s", quoted);
	}

	model = ai_agent_get_model(agent);
	if (model != NULL && model[0] != '\0')
	{
		g_autofree gchar *word = g_strconcat("--model=", model, NULL);
		g_autofree gchar *quoted = g_shell_quote(word);

		g_string_append_printf(remote, " %s", quoted);
	}

	argv = g_strv_builder_new();
	g_strv_builder_add(argv, self->ssh_program);
	for (i = 0; options[i] != NULL; i++) g_strv_builder_add(argv, options[i]);
	g_strv_builder_add(argv, "--");
	g_strv_builder_add(argv, self->host);
	g_strv_builder_add(argv, remote->str);

	return g_strv_builder_end(argv);
}

/*
 * All of the agent's side of it, as one text.  `ai` keeps no history
 * between runs, so a follow-up carries the conversation with it: the
 * newest part that fits, and the question last.
 */
static gchar *
build_input(AiAgent *agent)
{
	GList              *history = ai_agent_get_history(agent);
	GList              *last = g_list_last(history);
	const gchar        *system = ai_agent_get_system_prompt(agent);
	g_autoptr(GString)  earlier = g_string_new(NULL);
	g_autofree gchar   *question = NULL;
	GString            *out = g_string_new(NULL);
	GList              *iter;

	if (last != NULL) question = ai_message_get_text(last->data);

	for (iter = last != NULL ? last->prev : NULL; iter != NULL;
	     iter = iter->prev)
	{
		g_autofree gchar *text = ai_message_get_text(iter->data);
		g_autofree gchar *line = NULL;

		if (text == NULL || text[0] == '\0') continue;
		line = g_strdup_printf("%s: %s\n\n",
			ai_message_get_role(iter->data) == AI_ROLE_USER ? "User" : "You",
			text);
		if (earlier->len + strlen(line) > HISTORY_SENT) break;
		g_string_prepend(earlier, line);
	}

	if (system != NULL && system[0] != '\0')
		g_string_append_printf(out, "%s\n\n", system);
	if (earlier->len > 0)
		g_string_append_printf(out, "Earlier in this conversation:\n\n%s"
		                       "Now:\n\n", earlier->str);
	g_string_append(out, question != NULL ? question : "");

	return g_string_free(out, FALSE);
}

/* ================================================================
 * Running
 * ================================================================ */

/* stdout, stderr and the process have all ended: say how it went. */
static void
run_conclude(Run *run)
{
	AiAgent          *agent = run->agent;
	g_autofree gchar *why = NULL;
	g_autoptr(GError) problem = NULL;
	gint              status;

	if (run->cancel_id != 0)
	{
		g_cancellable_disconnect(run->cancellable, run->cancel_id);
		run->cancel_id = 0;
	}

	if (g_hash_table_lookup(run->worker->runs, ai_agent_get_id(agent)) == run)
		g_hash_table_remove(run->worker->runs, ai_agent_get_id(agent));

	status = g_subprocess_get_if_exited(run->process)
		? g_subprocess_get_exit_status(run->process) : -1;
	why = g_strstrip(ai_subprocess_utf8_tail(run->errors->str,
	                                         (gssize)run->errors->len,
	                                         AI_SUBPROCESS_STDERR_TAIL_MAX));

	/* What it said is its answer, whatever became of it. */
	ai_agent_commit_run_internal(agent, run->output->len > 0
		? g_list_append(NULL, ai_message_new_assistant(run->output->str))
		: NULL);

	if (ai_agent_state_is_settled(ai_agent_get_state(agent)))
	{
		if (run->output->len > 0 && ai_agent_get_result(agent) == NULL)
			ai_agent_set_result(agent, run->output->str);
		g_task_return_new_error(run->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
		                        "agent '%s' was cancelled",
		                        ai_agent_get_id(agent));
		return;
	}

	/* One turn, as far as anybody here can tell.  `ai` does not say what
	 * it used, and unknown is not free. */
	ai_agent_record_turn(agent, 0, 0, -1);
	if (run->output->len > 0) ai_agent_set_result(agent, run->output->str);

	if (run->too_long)
		problem = g_error_new(AI_ERROR, AI_ERROR_INVALID_RESPONSE,
		                      "the agent on %s wrote more than %d MiB",
		                      run->worker->host, OUTPUT_MAX / (1024 * 1024));
	else if (status == SSH_FAILED)
		problem = g_error_new(AI_ERROR, AI_ERROR_TOOL_ERROR,
		                      "cannot reach %s: %s", run->worker->host,
		                      why[0] != '\0' ? why : "ssh gave no reason");
	else if (status != 0)
		problem = g_error_new(AI_ERROR, AI_ERROR_TOOL_ERROR,
		                      "the agent on %s ended with status %d: %s",
		                      run->worker->host, status,
		                      why[0] != '\0' ? why : "no reason given");
	else if (ai_agent_get_schema_internal(agent) != NULL)
		ai_agent_submit_output(agent, run->output->str, &problem);

	if (problem != NULL)
	{
		g_task_return_error(run->task, g_error_copy(problem));
		ai_agent_take_error(agent, (GError *)g_steal_pointer(&problem));
		ai_agent_set_state(agent, AI_AGENT_STATE_FAILED);
		return;
	}

	g_task_return_boolean(run->task, TRUE);
	ai_agent_set_state(agent, AI_AGENT_STATE_DONE);
}

static void
run_part_ended(Run *run)
{
	run->open--;
	if (run->open == 0) run_conclude(run);
}

/* A chunk of stdout, which may end in the middle of a character. */
static void
run_take_output(Run *run, const gchar *data, gsize length)
{
	const gchar        *end;
	g_autofree gchar   *text = NULL;
	g_autoptr(AiEvent)  event = NULL;
	gsize               rest;

	g_string_append_len(run->partial, data, (gssize)length);
	g_utf8_validate(run->partial->str, (gssize)run->partial->len, &end);
	rest = run->partial->len - (gsize)(end - run->partial->str);

	/* Three bytes can be the start of one; more are not text at all. */
	if (rest > 3)
	{
		text = g_utf8_make_valid(run->partial->str, (gssize)run->partial->len);
		g_string_truncate(run->partial, 0);
	}
	else
	{
		text = g_strndup(run->partial->str, (gsize)(end - run->partial->str));
		g_string_erase(run->partial, 0, end - run->partial->str);
	}

	if (text[0] == '\0') return;

	g_string_append(run->output, text);
	event = ai_event_new_text_delta(text);
	ai_agent_publish_event(run->agent, event);
}

static void
on_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run               *run = user_data;
	GInputStream      *stream = G_INPUT_STREAM(source);
	g_autoptr(GBytes)  bytes = NULL;
	gboolean           is_output;

	is_output = stream == g_subprocess_get_stdout_pipe(run->process);
	bytes = g_input_stream_read_bytes_finish(stream, result, NULL);

	if (bytes == NULL || g_bytes_get_size(bytes) == 0)
	{
		run_part_ended(run);
		run_unref(run);
		return;
	}

	if (!is_output)
	{
		ai_subprocess_tail_append(run->errors, g_bytes_get_data(bytes, NULL),
		                          g_bytes_get_size(bytes),
		                          AI_SUBPROCESS_STDERR_TAIL_MAX);
	}
	else if (run->output->len + g_bytes_get_size(bytes) > OUTPUT_MAX)
	{
		/* Read on to the end, so the child is not stuck on a full pipe
		 * while it is being stopped. */
		if (!run->too_long)
			ai_subprocess_kill_tree_async(run->process,
			                              AI_SUBPROCESS_TREE_GRACE_MS);
		run->too_long = TRUE;
	}
	else
	{
		run_take_output(run, g_bytes_get_data(bytes, NULL),
		                g_bytes_get_size(bytes));
	}

	run_read(run, stream);
	run_unref(run);
}

static void
run_read(Run *run, GInputStream *stream)
{
	g_input_stream_read_bytes_async(stream, 16 * 1024, G_PRIORITY_DEFAULT, NULL,
	                                on_read, run_ref(run));
}

static void
on_exited(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;

	g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	run_part_ended(run);
	run_unref(run);
}

static void
on_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GOutputStream *stream = G_OUTPUT_STREAM(source);

	(void)user_data;

	/* A failed write is a child that has gone, which the exit tells. */
	g_output_stream_write_all_finish(stream, result, NULL, NULL);
	g_output_stream_close_async(stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
}

static gboolean
run_kill(gpointer user_data)
{
	Run *run = user_data;

	if (run->open > 0)
		ai_subprocess_kill_tree_async(run->process, AI_SUBPROCESS_TREE_GRACE_MS);
	return G_SOURCE_REMOVE;
}

/* Any thread, and possibly while it is being connected. */
static void
on_cancelled(GCancellable *cancellable, gpointer user_data)
{
	Run     *run = user_data;
	GSource *source = g_idle_source_new();

	(void)cancellable;

	g_source_set_callback(source, run_kill, run_ref(run), run_unref);
	g_source_attach(source, run->context);
	g_source_unref(source);
}

static void
ssh_start_async(
	AiAgentWorker       *worker,
	AiAgent             *agent,
	const gchar         *prompt,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	AiSshWorker                     *self = AI_SSH_WORKER(worker);
	g_autoptr(GSubprocessLauncher)   launcher = NULL;
	g_autoptr(GSubprocess)           process = NULL;
	g_autoptr(GTask)                 task = NULL;
	g_autoptr(GError)                error = NULL;
	g_auto(GStrv)                    argv = NULL;
	gchar                           *input;
	GOutputStream                   *into;
	gsize                            length;
	Run                             *run;

	task = g_task_new(worker, cancellable, callback, user_data);
	g_task_set_source_tag(task, ssh_start_async);

	ai_agent_begin_run(agent, prompt);
	ai_agent_set_state(agent, AI_AGENT_STATE_RUNNING);

	if (ai_agent_get_schema_internal(agent) != NULL)
	{
		g_autofree gchar *wanted = g_strdup_printf(
			"When you are done, reply with one JSON value and nothing else: "
			"no prose, no code fence. It must fit this JSON Schema:\n%s",
			ai_agent_get_output_schema(agent));

		ai_agent_amend_prompt_internal(agent, wanted);
	}

	ai_subprocess_ignore_sigpipe();

	argv = ai_ssh_worker_build_argv(self, agent);
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	/* Its own group, so that stopping it reaches a ProxyCommand too. */
	g_subprocess_launcher_set_child_setup(launcher,
	                                      ai_subprocess_child_setup_own_group,
	                                      NULL, NULL);
	process = g_subprocess_launcher_spawnv(launcher,
	                                       (const gchar * const *)argv, &error);

	if (process == NULL)
	{
		ai_agent_commit_run_internal(agent, NULL);
		g_task_return_error(task, g_error_copy(error));
		ai_agent_take_error(agent, (GError *)g_steal_pointer(&error));
		ai_agent_set_state(agent, AI_AGENT_STATE_FAILED);
		return;
	}

	run = g_new0(Run, 1);
	run->refs = 1;
	run->worker = g_object_ref(self);
	run->agent = g_object_ref(agent);
	run->task = (GTask *)g_steal_pointer(&task);
	run->process = (GSubprocess *)g_steal_pointer(&process);
	run->cancellable = g_object_ref(ai_agent_get_cancellable(agent));
	run->context = g_main_context_ref_thread_default();
	run->output = g_string_new(NULL);
	run->partial = g_string_new(NULL);
	run->errors = g_string_new(NULL);
	run->open = 3;

	g_hash_table_replace(self->runs, g_strdup(ai_agent_get_id(agent)), run);

	input = build_input(agent);
	length = strlen(input);
	into = g_subprocess_get_stdin_pipe(run->process);
	g_object_set_data_full(G_OBJECT(into), "ai-ssh-input", input, g_free);
	g_output_stream_write_all_async(into, input, length, G_PRIORITY_DEFAULT,
	                                NULL, on_written, NULL);

	run_read(run, g_subprocess_get_stdout_pipe(run->process));
	run_read(run, g_subprocess_get_stderr_pipe(run->process));
	g_subprocess_wait_async(run->process, NULL, on_exited, run_ref(run));

	run->cancel_id = g_cancellable_connect(run->cancellable,
	                                       G_CALLBACK(on_cancelled), run, NULL);
	run_unref(run);
}

static gboolean
ssh_start_finish(AiAgentWorker *worker, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, worker), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static gchar *
ssh_read_output(AiAgentWorker *worker, AiAgent *agent, GError **error)
{
	Run *run = g_hash_table_lookup(AI_SSH_WORKER(worker)->runs,
	                               ai_agent_get_id(agent));

	(void)error;

	if (ai_agent_get_result(agent) != NULL)
		return g_strdup(ai_agent_get_result(agent));

	return run != NULL && run->output->len > 0 ? g_strdup(run->output->str)
	                                           : NULL;
}

static gboolean
ssh_cancel(AiAgentWorker *worker, AiAgent *agent, GError **error)
{
	(void)worker;
	(void)error;

	ai_agent_cancel(agent);
	return TRUE;
}

static void
ssh_worker_iface_init(AiAgentWorkerInterface *iface)
{
	iface->start_async = ssh_start_async;
	iface->start_finish = ssh_start_finish;
	iface->read_output = ssh_read_output;
	iface->cancel = ssh_cancel;

	/* No steering: the one-shot `ai` reads its stdin once.  A message waits
	 * for the next run. */
}
