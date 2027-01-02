/*
 * ai-gui-panel-scripts.c - The project's scripts, each run once approved
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: a script's name: asks to run it.
 *
 * The file is the repository's, so anybody who can push to it can write a
 * script.  What is approved is the exact command that is shown.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "ai-gui-project.h"

#include "core/ai-subprocess-util.h"

#include <string.h>

#define OUTPUT_MAX (400 * 1024)   /* characters kept of a run */

/* A run outlives the panel: it belongs to the conversation. */
typedef struct
{
	gint            refs;
	gchar          *name;
	GSubprocess    *process;
	GtkTextBuffer  *output;
	GByteArray     *rest;
	gchar           bytes[4096];
	gint64          started;
	gint64          ended;
	gint            status;      /* once it ended: exit status, -1 for a signal */
	gboolean        stopping;
	gboolean        stop_on_settle;
	GObject        *changed;     /* notify::name tells the panels */
} Run;

typedef struct
{
	gchar         *soon;
	AiProjectFile *file;
	gulong         watching;
	GObject       *board;
} State;

static Run *
run_ref(Run *run)
{
	run->refs++;
	return run;
}

static void
run_unref(gpointer data)
{
	Run *run = data;

	if (--run->refs > 0)
		return;
	g_free(run->name);
	g_clear_object(&run->process);
	g_clear_object(&run->output);
	g_byte_array_unref(run->rest);
	g_clear_object(&run->changed);
	g_free(run);
}

static void
state_free(gpointer data)
{
	State *self = data;

	if (self->board != NULL)
		g_signal_handler_disconnect(self->board, self->watching);
	g_clear_object(&self->board);
	g_clear_object(&self->file);
	g_free(self->soon);
	g_free(self);
}

/* The runs of a conversation, and something that says when one changed. */
static GHashTable *
runs_of(AiGuiKit *kit, GObject **board)
{
	GObject *session = G_OBJECT(ai_gui_kit_session(kit));
	GHashTable *runs = g_object_get_data(session, "ai-script-runs");

	if (runs == NULL)
	{
		runs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, run_unref);
		g_object_set_data_full(session, "ai-script-runs", runs, (GDestroyNotify)g_hash_table_unref);
		g_object_set_data_full(session, "ai-script-board", g_object_ref_sink(gtk_adjustment_new(0, 0, 1e9, 1, 1, 0)), g_object_unref);
	}
	if (board != NULL)
		*board = g_object_get_data(session, "ai-script-board");
	return runs;
}

static void
run_tell(Run *run)
{
	GtkAdjustment *board = GTK_ADJUSTMENT(run->changed);

	gtk_adjustment_set_value(board, gtk_adjustment_get_value(board) + 1.0);
}

/* ---- output -------------------------------------------------------------------------- */

static void
run_append(Run *run, const gchar *text)
{
	GtkTextIter end, cut;
	gint extra;

	if (*text == '\0')
		return;
	gtk_text_buffer_get_end_iter(run->output, &end);
	gtk_text_buffer_insert(run->output, &end, text, -1);
	extra = gtk_text_buffer_get_char_count(run->output) - OUTPUT_MAX;
	if (extra <= 0)
		return;
	gtk_text_buffer_get_start_iter(run->output, &end);
	gtk_text_buffer_get_iter_at_offset(run->output, &cut, extra);
	gtk_text_iter_forward_line(&cut);
	gtk_text_buffer_delete(run->output, &end, &cut);
}

static void
on_waited(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;
	g_autofree gchar *line = NULL;

	g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	run->ended = g_get_monotonic_time();
	run->status = g_subprocess_get_if_exited(run->process) ? g_subprocess_get_exit_status(run->process) : -1;
	line = run->status < 0 ? g_strdup(run->stopping ? _("\n[stopped]\n") : _("\n[ended by a signal]\n"))
		: g_strdup_printf(_("\n[ended with status %d]\n"), run->status);
	run_append(run, line);
	run_tell(run);
	run_unref(run);
}

static void
on_output(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;
	gssize got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);

	if (got <= 0)
	{
		run_unref(run);
		return;
	}
	{
		g_autofree gchar *text = ai_gui_output_text(run->bytes, (gsize)got, run->rest);

		run_append(run, text);
	}
	g_input_stream_read_async(G_INPUT_STREAM(source), run->bytes, sizeof run->bytes, G_PRIORITY_DEFAULT, NULL, on_output, run);
}

/* ---- starting --------------------------------------------------------------------------- */

typedef struct
{
	AiProjectFile   *file;
	AiProjectScript *script;
	gboolean         approve;
} Start;

static void
start_free(gpointer data)
{
	Start *start = data;

	g_object_unref(start->file);
	g_object_unref(start->script);
	g_free(start);
}

static Start *
start_new(AiProjectFile *file, AiProjectScript *script, gboolean approve)
{
	Start *start = g_new0(Start, 1);

	start->file = g_object_ref(file);
	start->script = g_object_ref(script);
	start->approve = approve;
	return start;
}

static gpointer
do_start(gpointer input, GCancellable *cancellable, GError **error)
{
	Start *start = input;

	if (start->approve && !ai_project_file_approve(start->file, start->script, cancellable, error))
		return NULL;
	return ai_project_file_spawn(start->file, start->script, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE,
	                             cancellable, error);
}

static void
on_started(AiGuiKit *kit, gpointer result, const GError *error)
{
	const gchar *name = g_object_get_data(G_OBJECT(kit), "starting");
	GObject *board;
	GHashTable *runs;
	const gchar *pid;
	Run *run;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		ai_gui_kit_refresh(kit);
		return;
	}
	runs = runs_of(kit, &board);
	run = g_new0(Run, 1);
	run->refs = 1;
	run->name = g_strdup(name);
	run->stop_on_settle = g_object_get_data(G_OBJECT(kit), "starting-ends") != NULL;
	run->process = g_object_ref(result);
	run->output = gtk_text_buffer_new(NULL);
	run->rest = g_byte_array_new();
	run->started = g_get_monotonic_time();
	run->changed = g_object_ref(board);
	g_hash_table_replace(runs, run->name, run);
	g_subprocess_wait_async(run->process, NULL, on_waited, run_ref(run));
	g_input_stream_read_async(g_subprocess_get_stdout_pipe(run->process), run->bytes, sizeof run->bytes, G_PRIORITY_DEFAULT, NULL,
	                          on_output, run_ref(run));
	/* A server it starts is then shown among the dev servers. */
	pid = g_subprocess_get_identifier(run->process);
	if (pid != NULL && ai_gui_kit_dev_servers(kit) != NULL)
		ai_dev_servers_add_process(ai_gui_kit_dev_servers(kit), (gint)g_ascii_strtoll(pid, NULL, 10));
	ai_gui_kit_refresh(kit);
	ai_gui_kit_update_detail(kit);
}

static void
start_script(AiGuiKit *kit, AiProjectFile *file, AiProjectScript *script, gboolean approve)
{
	g_autofree gchar *doing = g_strdup_printf(_("Starting %s"), ai_project_script_get_name(script));

	g_object_set_data_full(G_OBJECT(kit), "starting", g_strdup(ai_project_script_get_name(script)), g_free);
	g_object_set_data(G_OBJECT(kit), "starting-ends", GINT_TO_POINTER(ai_project_script_get_stop_on_settle(script)));
	ai_gui_kit_act(kit, doing, do_start, start_new(file, script, approve), start_free, on_started, g_object_unref);
}

static void
on_approved(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Start *start = data;

	start_script(kit, start->file, start->script, TRUE);
}

guint
ai_gui_scripts_stop_on_settle(AiGuiSession *session)
{
	GHashTable *runs = g_object_get_data(G_OBJECT(session), "ai-script-runs");
	GHashTableIter iter;
	gpointer value;
	guint n = 0;

	if (runs == NULL)
		return 0;
	g_hash_table_iter_init(&iter, runs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Run *run = value;

		if (run->ended != 0 || !run->stop_on_settle || run->stopping)
			continue;
		run->stopping = TRUE;
		ai_subprocess_kill_tree_async(run->process, 3000);
		n++;
	}
	return n;
}

static gchar *
when_text(AiProjectScript *script)
{
	g_autoptr(GString) out = g_string_new(NULL);

	if (ai_project_script_get_run_on_worktree_create(script))
		g_string_append(out, _("It also asks to run in every new worktree. "));
	if (ai_project_script_get_run_on_settle(script))
		g_string_append(out, _("It also asks to run when a conversation is settled. "));
	if (ai_project_script_get_stop_on_settle(script))
		g_string_append(out, _("It is stopped when the conversation is settled. "));
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
ask_to_run(AiGuiKit *kit, AiProjectScript *script)
{
	State *self = ai_gui_kit_state(kit);
	g_autofree gchar *command = ai_project_script_dup_command_line(script);
	g_autofree gchar *when = when_text(script);
	g_autofree gchar *title = NULL;
	g_autofree gchar *text = NULL;

	if (ai_project_script_get_is_approved(script))
	{
		start_script(kit, self->file, script, FALSE);
		return;
	}
	title = g_strdup_printf(_("Allow the script \xe2\x80\x9c%s\xe2\x80\x9d of this repository?"), ai_project_script_get_name(script));
	text = g_strdup_printf(_("%s\n\nIn: %s/%s\n%s\n\nIt comes from .ai-glib.yaml in the repository and runs as you, with everything you may do. "
	                         "If the command or a file it names changes, you are asked again."),
	                       command, ai_project_file_get_root(self->file), ai_project_script_get_directory(script) != NULL
	                       ? ai_project_script_get_directory(script) : "", when);
	ai_gui_kit_confirm(kit, title, text, _("Allow this command and run it"), FALSE, on_approved, start_new(self->file, script, TRUE), start_free);
}

/* ---- the panel ------------------------------------------------------------------------------- */

static gpointer
do_load(gpointer input, GCancellable *cancellable, GError **error)
{
	return ai_project_file_load(input, cancellable, error);
}

static gboolean
is_running(Run *run)
{
	return run != NULL && run->ended == 0;
}

static void
rows_make(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);
	GHashTable *runs = runs_of(kit, NULL);
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_object_unref);
	guint i, running = 0;
	g_autofree gchar *caption = NULL;

	for (i = 0; i < ai_project_file_get_n_scripts(self->file); i++)
	{
		AiProjectScript *script = ai_project_file_get_script(self->file, i);
		const gchar *name = ai_project_script_get_name(script);
		g_autofree gchar *command = ai_project_script_dup_command_line(script);
		Run *run = g_hash_table_lookup(runs, name);
		AiGuiRow *row = ai_gui_row_new(name, name, command);

		row->icon = "utilities-terminal-symbolic";
		running += is_running(run);
		if (is_running(run))
			ai_gui_row_set_badge(row, _("running"), AI_GUI_TONE_WORK);
		else if (run != NULL && run->status == 0)
			ai_gui_row_set_badge(row, _("done"), AI_GUI_TONE_OK);
		else if (run != NULL)
			ai_gui_row_set_badge(row, run->stopping ? _("stopped") : _("failed"), run->stopping ? AI_GUI_TONE_DIM : AI_GUI_TONE_BAD);
		else if (!ai_project_script_get_is_approved(script))
			ai_gui_row_set_badge(row, _("asks first"), AI_GUI_TONE_WARN);
		row->tone = is_running(run) ? AI_GUI_TONE_WORK : AI_GUI_TONE_NONE;
		ai_gui_row_set_data(row, g_object_ref(script), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = running > 0 ? g_strdup_printf(_("%u running"), running) : g_strdup(".ai-glib.yaml");
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
}

static void
on_board(GtkAdjustment *board, gpointer user_data)
{
	AiGuiKit *kit = user_data;

	if (((State *)ai_gui_kit_state(kit))->file != NULL && ai_gui_kit_session(kit) != NULL)
		rows_make(kit);
}

static void
on_loaded(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	g_autofree gchar *soon = g_steal_pointer(&self->soon);
	AiProjectScript *script;

	/* The runs are the session's, and it can go while the file is read. */
	if (ai_gui_kit_session(kit) == NULL)
		return;
	g_set_object(&self->file, result);
	if (error != NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			ai_gui_kit_show_empty(kit, "utilities-terminal-symbolic", _("No scripts"),
			                      _("This project has no .ai-glib.yaml. It names the project's scripts, such as setup, dev and test, for everybody who works on it:\n\nversion: 1\nscripts:\n  test: { run: [make, test] }"));
		else
			ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (ai_project_file_get_n_scripts(self->file) == 0)
	{
		ai_gui_kit_show_empty(kit, "utilities-terminal-symbolic", _("No scripts"), _("The project file names none."));
		return;
	}
	rows_make(kit);
	script = soon != NULL ? ai_project_file_find_script(self->file, soon) : NULL;
	if (script != NULL)
	{
		ai_gui_kit_select(kit, soon);
		ask_to_run(kit, script);
	}
	else if (soon != NULL)
		ai_gui_kit_say(kit, _("There is no script called %s"), soon);
}

static void
on_refresh(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);

	if (!ai_gui_kit_need_session(kit))
		return;
	if (self->board == NULL)
	{
		runs_of(kit, &self->board);
		g_object_ref(self->board);
		self->watching = g_signal_connect(self->board, "value-changed", G_CALLBACK(on_board), kit);
	}
	ai_gui_kit_show_loading(kit, _("Reading .ai-glib.yaml\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_load, g_strdup(ai_gui_kit_directory(kit)), g_free, on_loaded, g_object_unref);
}

static void
on_switched(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);

	if (self->board != NULL)
		g_signal_handler_disconnect(self->board, self->watching);
	g_clear_object(&self->board);
	g_clear_object(&self->file);
}

static void
on_output_changed(GtkTextBuffer *buffer, gpointer user_data)
{
	GtkTextView *view = user_data;
	GtkTextIter end;

	gtk_text_buffer_get_end_iter(buffer, &end);
	gtk_text_view_scroll_to_iter(view, &end, 0.0, FALSE, 0.0, 1.0);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiProjectScript *script = row->data;
	Run *run = g_hash_table_lookup(runs_of(kit, NULL), row->id);
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL), *view, *scroll;
	g_autofree gchar *command = ai_project_script_dup_command_line(script);
	g_autofree gchar *when = when_text(script);

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_text(card, command, TRUE, FALSE);
	ai_gui_card_fact(card, _("In"), ai_project_script_get_directory(script), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Allowed"), ai_project_script_get_is_approved(script) ? _("yes, exactly this") : _("not yet"),
	                 ai_project_script_get_is_approved(script) ? AI_GUI_TONE_OK : AI_GUI_TONE_WARN);
	if (*when != '\0')
		ai_gui_card_text(card, when, FALSE, TRUE);
	if (run == NULL)
		return page;
	card = ai_gui_card_new(page, _("Output"));
	view = gtk_text_view_new_with_buffer(run->output);
	gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 12);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 12);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 8);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 8);
	gtk_widget_add_css_class(view, "aip-editor");
	gtk_widget_add_css_class(view, "aip-clear");
	scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
	gtk_widget_set_size_request(scroll, -1, 300);
	ai_gui_card_append(card, scroll);
	g_signal_connect_object(run->output, "changed", G_CALLBACK(on_output_changed), view, G_CONNECT_AFTER);
	return page;
}

static void
act_run(AiGuiKit *kit, AiGuiRow *row)
{
	ask_to_run(kit, row->data);
}

static gchar *
why_run(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && is_running(g_hash_table_lookup(runs_of(kit, NULL), row->id)) ? g_strdup(_("it is running")) : NULL;
}

static void
act_stop(AiGuiKit *kit, AiGuiRow *row)
{
	Run *run = g_hash_table_lookup(runs_of(kit, NULL), row->id);

	if (!is_running(run))
		return;
	run->stopping = TRUE;
	/* Everything it started too, politely first. */
	ai_subprocess_kill_tree_async(run->process, 3000);
	ai_gui_kit_say(kit, _("Stopping %s"), row->title);
}

static gchar *
why_stop(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && is_running(g_hash_table_lookup(runs_of(kit, NULL), row->id)) ? NULL : g_strdup("");
}

static void
act_servers(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "devservers", NULL);
}

static void
act_compose(AiGuiKit *kit, AiGuiRow *row)
{
	Run *run = g_hash_table_lookup(runs_of(kit, NULL), row->id);
	GtkTextIter start, end;
	g_autofree gchar *text = NULL;
	g_autofree gchar *quoted = NULL;
	const gchar *from;

	if (run == NULL || ai_gui_kit_window(kit) == NULL)
		return;
	gtk_text_buffer_get_bounds(run->output, &start, &end);
	text = gtk_text_buffer_get_text(run->output, &start, &end, FALSE);
	g_strstrip(text);
	/* The end of it: that is where it went wrong. */
	from = text;
	while (strlen(from) > 8000 && strchr(from, '\n') != NULL)
		from = strchr(from, '\n') + 1;
	quoted = g_strdup_printf(_("`%s` said:\n~~~~~~\n%s\n~~~~~~\n"), row->title, from);
	ai_gui_window_compose(ai_gui_kit_window(kit), quoted);
}

static gchar *
why_output(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && g_hash_table_contains(runs_of(kit, NULL), row->id) ? NULL : g_strdup("");
}

static const AiGuiAct ACTS[] = {
	{ "e", N_("Run"), NULL, AI_GUI_ACT_PRIMARY, act_run, why_run },
	{ "x", N_("Stop"), NULL, AI_GUI_ACT_PRIMARY | AI_GUI_ACT_DANGER, act_stop, why_stop },
	{ "y", N_("Put its output in the message"), NULL, 0, act_compose, why_output },
	{ "s", N_("Dev servers"), "network-server-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_servers, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	State *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
scripts_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->soon = g_strdup(argument);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_switched(kit, on_switched);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "scripts", on_go);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_scripts = {
	"scripts", N_("Project scripts"), "media-playback-start-symbolic", "project-scripts", FALSE,
	scripts_create, ai_gui_kit_set_session, ai_gui_kit_key
};
