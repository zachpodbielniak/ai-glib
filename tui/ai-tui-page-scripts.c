/*
 * ai-tui-page-scripts.c - .ai-glib.yaml's scripts, their approval and output
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A script runs after its exact command was shown and allowed, and it runs
 * on when the page closes: the runs belong to the program and the page only
 * looks at them.
 */

#include "ai-tui-page-scripts.h"
#include "ai-tui-pages-list.h"

#include "core/ai-subprocess-util.h"

#include <signal.h>
#include <string.h>

#define MAX_OUTPUT (256 * 1024)

enum { ROW_SCRIPT = 1, ROW_RUN };

/* ---- what runs ------------------------------------------------------------------- */

typedef struct
{
	gint          refs;
	gchar        *root;
	gchar        *name;
	gchar        *command;
	GSubprocess  *process;
	GString      *output;
	gboolean      cut;
	gboolean      running;
	gboolean      stop_on_settle;
	gint          status;
	gint64        started;
	gint64        ended;
	guint         id;
	gchar         buffer[4096];
} Run;

static GPtrArray *runs;      /* Run, newest first */
static guint last_id;
static GHookList listeners;
static gboolean listeners_ready;

static void
run_unref(gpointer data)
{
	Run *run = data;

	if (--run->refs > 0)
		return;
	g_free(run->root);
	g_free(run->name);
	g_free(run->command);
	g_clear_object(&run->process);
	g_string_free(run->output, TRUE);
	g_free(run);
}

static void
tell_listeners(void)
{
	if (listeners_ready)
		g_hook_list_invoke(&listeners, FALSE);
}

static void read_more(Run *run, GInputStream *stream);

static void
on_read(GObject *source, GAsyncResult *result, gpointer data)
{
	Run *run = data;
	gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);

	if (n > 0)
	{
		g_string_append_len(run->output, run->buffer, n);
		/* the end is what matters; a server writes for days */
		if (run->output->len > MAX_OUTPUT)
		{
			const gchar *line = memchr(run->output->str + run->output->len - MAX_OUTPUT / 2, '\n', MAX_OUTPUT / 2);

			g_string_erase(run->output, 0, line != NULL ? line + 1 - run->output->str : MAX_OUTPUT / 2);
			run->cut = TRUE;
		}
		tell_listeners();
		read_more(run, G_INPUT_STREAM(source));
	}
	run_unref(run);
}

static void
read_more(Run *run, GInputStream *stream)
{
	run->refs++;
	g_input_stream_read_async(stream, run->buffer, sizeof run->buffer, G_PRIORITY_DEFAULT_IDLE, NULL, on_read, run);
}

static void
on_ended(GObject *source, GAsyncResult *result, gpointer data)
{
	Run *run = data;
	GSubprocess *process = G_SUBPROCESS(source);

	g_subprocess_wait_finish(process, result, NULL);
	run->running = FALSE;
	run->ended = g_get_real_time();
	run->status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -g_subprocess_get_term_sig(process);
	tell_listeners();
	run_unref(run);
}

static Run *
run_new(const gchar *root, const gchar *name, const gchar *command, GSubprocess *process)
{
	Run *run = g_new0(Run, 1);

	run->refs = 1;
	run->root = g_strdup(root);
	run->name = g_strdup(name);
	run->command = g_strdup(command);
	run->process = g_object_ref(process);
	run->output = g_string_new(NULL);
	run->running = TRUE;
	run->started = g_get_real_time();
	run->id = ++last_id;
	if (runs == NULL)
		runs = g_ptr_array_new_with_free_func(run_unref);
	g_ptr_array_insert(runs, 0, run);
	run->refs++;
	g_subprocess_wait_async(process, NULL, on_ended, run);
	if (g_subprocess_get_stdout_pipe(process) != NULL)
		read_more(run, g_subprocess_get_stdout_pipe(process));
	return run;
}

static void
run_stop(Run *run)
{
	if (run->running)
		ai_subprocess_kill_tree_async(run->process, 5000);
}

guint
ai_tui_scripts_count_running(void)
{
	guint i, n = 0;

	for (i = 0; runs != NULL && i < runs->len; i++)
		n += ((Run *)g_ptr_array_index(runs, i))->running;
	return n;
}

void
ai_tui_scripts_stop_all(void)
{
	guint i;

	for (i = 0; runs != NULL && i < runs->len; i++)
		run_stop(g_ptr_array_index(runs, i));
}

guint
ai_tui_scripts_stop_on_settle(const gchar *directory)
{
	guint i, n = 0;

	for (i = 0; runs != NULL && i < runs->len; i++)
	{
		Run *run = g_ptr_array_index(runs, i);
		gsize length = strlen(run->root);

		if (!run->running || !run->stop_on_settle || strncmp(directory, run->root, length) != 0 ||
		    (directory[length] != '\0' && directory[length] != '/'))
			continue;
		run_stop(run);
		n++;
	}
	return n;
}

void
ai_tui_scripts_forget(void)
{
	guint i;

	for (i = runs != NULL ? runs->len : 0; i > 0; i--)
		if (!((Run *)g_ptr_array_index(runs, i - 1))->running)
			g_ptr_array_remove_index(runs, i - 1);
	if (runs != NULL && runs->len == 0)
		g_clear_pointer(&runs, g_ptr_array_unref);
	tell_listeners();
}

/* ---- the page ------------------------------------------------------------------------- */

typedef struct
{
	AiTuiBase      base;
	AiProjectFile *file;
	gboolean       missing;
	GHook         *hook;
} ScriptsPage;

static void
on_runs_changed(gpointer data)
{
	ai_tui_changed(data);
}

static gpointer
load_file(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	return ai_project_file_load(job->directory, cancellable, error);
}

static void
on_file(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ScriptsPage *self = page;

	(void)job;
	g_clear_object(&self->file);
	self->missing = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	if (self->missing)
		ai_tui_set_error(self, NULL);
	if (error == NULL)
		self->file = g_steal_pointer(result);
}

static void
scripts_load(gpointer page)
{
	AiTuiJob job = { 0 };

	job.directory = ai_tui_directory(page);
	ai_tui_load(page, "the project file", &job, load_file, g_object_unref, on_file);
}

static void
scripts_start(gpointer page, const gchar *argument)
{
	ScriptsPage *self = page;

	if (!listeners_ready)
	{
		g_hook_list_init(&listeners, sizeof(GHook));
		listeners_ready = TRUE;
	}
	self->hook = g_hook_alloc(&listeners);
	self->hook->data = self;
	self->hook->func = on_runs_changed;
	g_hook_append(&listeners, self->hook);
	if (argument != NULL)
	{
		g_autofree gchar *key = g_strconcat("script ", argument, NULL);

		ai_tui_select(self, key);
	}
}

static void
scripts_clear(gpointer page)
{
	ScriptsPage *self = page;

	g_hook_destroy_link(&listeners, self->hook);
	g_clear_object(&self->file);
}

static void
build_script(ScriptsPage *self, AiProjectScript *script)
{
	g_autofree gchar *key = g_strconcat("script ", ai_project_script_get_name(script), NULL);
	g_autofree gchar *command = ai_project_script_dup_command_line(script);
	gboolean open = ai_tui_row(self, key, ROW_SCRIPT, g_object_ref(script), g_object_unref, TRUE);

	ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, ai_project_script_get_name(script));
	ai_tui_cell(self, AI_TUI_CELL_LEFT, ai_project_script_get_is_approved(script) ? AI_STYLE_TOOL_OK : AI_STYLE_STATUS,
	            ai_project_script_get_is_approved(script) ? "allowed" : "not allowed yet");
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_CODE, command);
	if (open)
	{
		guint table = self->base.table;

		ai_tui_details(self);
		/* all of it: this is what a yes is for */
		ai_tui_field(self, "Runs", AI_STYLE_CODE, command);
		ai_tui_field(self, "In", AI_STYLE_TOOL_TARGET, ai_project_script_get_directory(script) != NULL
		             ? ai_project_script_get_directory(script) : "the top of the repository");
		if (ai_project_script_get_run_on_worktree_create(script))
			ai_tui_note(self, AI_STYLE_DIM, "Runs by itself in every new worktree, once it is allowed.");
		if (ai_project_script_get_run_on_settle(script))
			ai_tui_note(self, AI_STYLE_DIM, "Runs by itself when a session is settled, once it is allowed.");
		if (ai_project_script_get_stop_on_settle(script))
			ai_tui_note(self, AI_STYLE_DIM, "Is stopped when the session is settled, if it was started from here.");
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static void
build_run(ScriptsPage *self, Run *run)
{
	g_autofree gchar *key = g_strdup_printf("run %u", run->id);
	g_autofree gchar *when = ai_tui_ago(run->running ? run->started : run->ended);
	gboolean open;

	/* what was just started is what one wants to see */
	if (run->running && !g_hash_table_contains(self->base.folds, key))
		g_hash_table_insert(self->base.folds, g_strdup(key), GINT_TO_POINTER(TRUE));
	run->refs++;
	open = ai_tui_row(self, key, ROW_RUN, run, run_unref, TRUE);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, run->name);
	if (run->running)
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_PENDING, "running");
	else if (run->status == 0)
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_OK, "done");
	else if (run->status > 0)
		ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_TOOL_FAILED, "failed (%d)", run->status);
	else
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "stopped");
	ai_tui_cellf(self, AI_TUI_CELL_LEFT, AI_STYLE_DIM, "%s %s", run->running ? "since" : "ended", when);
	if (open)
	{
		guint table = self->base.table;

		ai_tui_details(self);
		if (run->cut)
			ai_tui_note(self, AI_STYLE_DIM, "(the beginning is gone)");
		if (run->output->len == 0)
			ai_tui_note(self, AI_STYLE_DIM, run->running ? "It has said nothing yet." : "It said nothing.");
		else
		{
			/* the end of it: a log is read from there */
			const gchar *text = run->output->str;
			const gchar *p = text + run->output->len;
			guint lines = 0;

			while (p > text && lines <= 200)
				lines += *--p == '\n';
			if (p > text)
				ai_tui_note(self, AI_STYLE_DIM, "(the last 200 lines)");
			ai_tui_text(self, AI_STYLE_DEFAULT, p > text ? p + 1 : text, 0);
		}
		ai_tui_details_end(self);
		self->base.table = table;
	}
}

static void
scripts_build(gpointer page)
{
	ScriptsPage *self = page;
	guint i, n = 0;

	for (i = 0; runs != NULL && i < runs->len; i++)
		n++;
	if (n > 0)
	{
		ai_tui_section(self, "runs", TRUE, "Started from here (%u)", n);
		for (i = 0; i < runs->len; i++)
			build_run(self, g_ptr_array_index(runs, i));
		ai_tui_section_end(self);
	}
	if (self->missing)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "This project has no .ai-glib.yaml.");
		ai_tui_note(self, AI_STYLE_DIM, "It names the project's scripts, such as setup, dev and test, for everybody who works on it.");
		return;
	}
	if (self->file == NULL)
		return;
	ai_tui_section(self, "scripts", TRUE, "Scripts (%u)", ai_project_file_get_n_scripts(self->file));
	if (ai_project_file_get_n_scripts(self->file) == 0)
		ai_tui_note(self, AI_STYLE_DIM, "The project file names none.");
	for (i = 0; i < ai_project_file_get_n_scripts(self->file); i++)
		build_script(self, ai_project_file_get_script(self->file, i));
	ai_tui_section_end(self);
	ai_tui_note(self, AI_STYLE_DIM, "The repository wrote these. One runs only after you allowed exactly what it says now.");
}

/* ---- running one --------------------------------------------------------------------------- */

static gpointer
spawn_script(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	if (job->flag && !ai_project_file_approve(job->object, job->other, cancellable, error))
		return NULL;
	return ai_project_file_spawn(job->object, job->other, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, cancellable, error);
}

static void
on_spawned(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ScriptsPage *self = page;
	AiDevServers *servers = ai_tui_shared(self, "dev-servers");
	g_autofree gchar *command = ai_project_script_dup_command_line(job->other);
	g_autofree gchar *key = NULL;
	Run *run;

	if (error != NULL)
	{
		scripts_load(self);
		return;
	}
	run = run_new(ai_project_file_get_root(job->object), ai_project_script_get_name(job->other), command, *result);
	run->stop_on_settle = ai_project_script_get_stop_on_settle(job->other);
	if (servers != NULL && g_subprocess_get_identifier(*result) != NULL)
		ai_dev_servers_add_process(servers, (gint)g_ascii_strtoll(g_subprocess_get_identifier(*result), NULL, 10));
	key = g_strdup_printf("run %u", run->id);
	ai_tui_select(self, key);
	if (job->flag)
		scripts_load(self);
}

static void
on_allowed(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *doing = g_strdup_printf("Starting %s", ai_project_script_get_name(job->other));

	(void)value;
	ai_tui_act(page, doing, "", job, spawn_script, g_object_unref, on_spawned);
}

static void
run_script(ScriptsPage *self, AiProjectScript *script)
{
	g_autofree gchar *command = ai_project_script_dup_command_line(script);
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };

	job.object = self->file;
	job.other = script;
	job.flag = !ai_project_script_get_is_approved(script);
	if (!job.flag)
	{
		on_allowed(self, "yes", &job);
		return;
	}
	question = g_strdup_printf("Allow %s and run it?\n%s", ai_project_script_get_name(script), command);
	ai_tui_confirm(self, question, "Yes, allow exactly this, and run it", &job, on_allowed);
}

static void
do_run(gpointer page)
{
	ScriptsPage *self = page;
	AiTuiRow *row = ai_tui_current(self);
	AiProjectScript *script;
	g_autofree gchar *key = NULL;

	if (row != NULL && row->kind == ROW_RUN)
	{
		script = self->file != NULL ? ai_project_file_find_script(self->file, ((Run *)row->item)->name) : NULL;
		if (script != NULL)
			run_script(self, script);
		return;
	}
	script = ai_tui_current_item(self, ROW_SCRIPT, "a script");
	if (script == NULL)
		return;
	key = g_strdup(row->key);
	if (!ai_project_script_get_is_approved(script) && !ai_tui_get_open(self, key, FALSE))
		ai_tui_set_open(self, key, TRUE);
	run_script(self, script);
}

static void
do_stop(gpointer page)
{
	Run *run = ai_tui_current_item(page, ROW_RUN, "one that runs");

	if (run == NULL)
		return;
	if (!run->running)
	{
		ai_tui_say(page, "It has ended");
		return;
	}
	run_stop(run);
	ai_tui_say(page, "%s was told to stop", run->name);
}

static void
do_forget(gpointer page)
{
	ai_tui_scripts_forget();
	ai_tui_changed(page);
}

static void
do_attach(gpointer page)
{
	AiTuiBase *b = page;
	Run *run = ai_tui_current_item(page, ROW_RUN, "a run");
	g_autofree gchar *valid = NULL;
	g_autofree gchar *text = NULL;

	if (run == NULL)
		return;
	valid = g_utf8_make_valid(run->output->len > 16000 ? run->output->str + run->output->len - 16000 : run->output->str, -1);
	text = g_strdup_printf("The output of `%s`%s:\n\n```\n%s\n```\n", run->command, run->running ? " so far" : "", valid);
	b->host->compose(b->host->data, text);
}

static void
scripts_open(gpointer page, AiTuiRow *row)
{
	g_autofree gchar *key = g_strdup(row->key);

	if (row->kind == ROW_SCRIPT)
		do_run(page);
	else
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
}

static const AiTuiCommand COMMANDS[] = {
	{ "x", "run it; asks once for each exact command", do_run },
	{ "K", "stop one that runs", do_stop },
	{ "i", "put its output into the composer", do_attach },
	{ "c", "forget the ones that ended", do_forget },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ScriptsPage), COMMANDS, scripts_start, scripts_load, scripts_build, scripts_open, scripts_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_scripts, "scripts", "Project scripts", "project-scripts", KIND,
                   "RET run  TAB command and output  K stop  i to the composer  ? keys")
