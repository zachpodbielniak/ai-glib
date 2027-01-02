/*
 * ai-gui-panel-kit.c - What every panel of ai-gui is made of
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"
#include "ai-gui-style.h"

#include "core/ai-theme.h"
#include "core/ai-visible-text-private.h"

#include <string.h>

/* From here on the details stand beside the list instead of over it. */
#define WIDE_FROM (640)

/* ================================================================
 * Rows
 * ================================================================ */

G_DEFINE_TYPE(AiGuiRow, ai_gui_row, G_TYPE_OBJECT)

static void
row_drop_data(AiGuiRow *self)
{
	if (self->data_free != NULL && self->data != NULL)
		self->data_free(self->data);
	self->data = NULL;
	self->data_free = NULL;
}

static void
ai_gui_row_finalize(GObject *object)
{
	AiGuiRow *self = AI_GUI_ROW(object);

	row_drop_data(self);
	g_free(self->id);
	g_free(self->title);
	g_free(self->subtitle);
	g_free(self->meta);
	g_free(self->badge);
	G_OBJECT_CLASS(ai_gui_row_parent_class)->finalize(object);
}

static void
ai_gui_row_class_init(AiGuiRowClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_gui_row_finalize;
}

static void
ai_gui_row_init(AiGuiRow *self)
{
}

AiGuiRow *
ai_gui_row_new(const gchar *id, const gchar *title, const gchar *subtitle)
{
	AiGuiRow *self = g_object_new(AI_GUI_TYPE_ROW, NULL);

	self->id = g_strdup(id);
	self->title = ai_gui_plain_line(title);
	if (subtitle != NULL && *subtitle != '\0')
		self->subtitle = ai_gui_plain_line(subtitle);
	return self;
}

AiGuiRow *
ai_gui_row_new_heading(const gchar *title)
{
	AiGuiRow *self = ai_gui_row_new(NULL, title, NULL);

	self->kind = AI_GUI_ROW_HEADING;
	return self;
}

void
ai_gui_row_set_badge(AiGuiRow *self, const gchar *badge, AiGuiTone tone)
{
	g_free(self->badge);
	self->badge = badge != NULL && *badge != '\0' ? ai_gui_plain_line(badge) : NULL;
	self->badge_tone = tone;
}

void
ai_gui_row_set_data(AiGuiRow *self, gpointer data, GDestroyNotify data_free)
{
	row_drop_data(self);
	self->data = data;
	self->data_free = data_free;
}

static gboolean
row_looks_like(AiGuiRow *a, AiGuiRow *b)
{
	return a->kind == b->kind && a->tone == b->tone && a->dim == b->dim && a->mono == b->mono &&
		a->depth == b->depth && a->badge_tone == b->badge_tone && a->icon == b->icon && a->tag == b->tag &&
		g_strcmp0(a->id, b->id) == 0 && g_strcmp0(a->title, b->title) == 0 &&
		g_strcmp0(a->subtitle, b->subtitle) == 0 && g_strcmp0(a->meta, b->meta) == 0 &&
		g_strcmp0(a->badge, b->badge) == 0;
}

static const gchar *
tone_class(AiGuiTone tone)
{
	switch (tone)
	{
		case AI_GUI_TONE_OK:   return "aip-tone-ok";
		case AI_GUI_TONE_WARN: return "aip-tone-warn";
		case AI_GUI_TONE_BAD:  return "aip-tone-bad";
		case AI_GUI_TONE_WORK: return "aip-tone-work";
		case AI_GUI_TONE_DIM:  return "aip-tone-dim";
		case AI_GUI_TONE_NONE:
		default:               return "aip-tone-none";
	}
}

static void
set_tone(GtkWidget *widget, AiGuiTone tone)
{
	guint i;

	for (i = AI_GUI_TONE_NONE; i <= AI_GUI_TONE_DIM; i++)
		gtk_widget_remove_css_class(widget, tone_class((AiGuiTone)i));
	gtk_widget_add_css_class(widget, tone_class(tone));
}

/* ================================================================
 * The kit
 * ================================================================ */

typedef struct
{
	gchar *key;
	gchar *what;
} KeyHelp;

/* A question that is on screen: a sheet in the panel, and the same one in
 * the minibuffer when there is one.  Whichever is answered first counts. */
typedef struct
{
	guint           serial;
	AiGuiAskFunc    func;
	gpointer        data;
	GDestroyNotify  data_free;
	gchar          *verb;
	gchar          *other;
	GtkTextBuffer  *text;    /* ai_gui_kit_write() */
} Question;

struct _AiGuiKit
{
	GtkWidget        parent_instance;
	AiGuiWindow     *window;       /* weak */
	AiGuiSession    *given;        /* open or not */
	AiGuiSession    *session;      /* @given once it is open */
	const AiGuiAct  *acts;
	gpointer         state;
	GDestroyNotify   state_free;

	AiGuiRefreshFunc refresh;
	AiGuiRefreshFunc switched;
	AiGuiRefreshFunc resized;
	AiGuiKeyFunc     key_hook;
	AiGuiDetailFunc  detail;
	AiGuiGoFunc      go;
	GPtrArray       *key_help;     /* KeyHelp */

	GCancellable    *life;         /* until the panel is gone */
	GCancellable    *loads[2];     /* the newest of the rows, and of the details */
	GCancellable    *acting;       /* the change that runs */
	guint            load_serials[2];
	guint            act_serial;

	GtkWidget       *root;
	GtkWidget       *head;
	GtkWidget       *caption;
	GtkWidget       *spinner;
	GtkWidget       *head_acts;
	GtkWidget       *head_menu;
	GtkWidget       *strip;
	GtkWidget       *strip_text;
	GtkWidget       *strip_button;
	GtkWidget       *filter;
	GtkWidget       *top;
	GtkWidget       *stack;
	GtkWidget       *page;         /* AdwStatusPage */
	GtkWidget       *page_button;
	GtkWidget       *list;
	GtkWidget       *list_scroll;
	GtkWidget       *list_box;     /* the filter and the list */
	GtkWidget       *paned;
	GtkWidget       *detail_scroll;
	GtkWidget       *content;
	GtkWidget       *sheet;
	GtkWidget       *help;
	GtkWidget       *bottom;
	GtkWidget       *bar;
	GtkWidget       *doing;
	GtkWidget       *doing_text;

	GPtrArray       *rows;         /* every row, filter or not */
	GListStore      *shown;
	GtkSingleSelection *selection;
	gboolean         taking;       /* the list is being replaced */
	gboolean         marks;        /* several rows at once */
	gboolean         helping;      /* the keys are on screen */
	gboolean         in_act;       /* what an action did is being told */
	gboolean         sticky;       /* the strip stays until somebody read it */
	gboolean         wide;
	gboolean         was_hidden;
	gboolean         detail_open;  /* narrow: over the list */
	const gchar     *before;       /* the page a sheet or the help covers */

	Question        *question;
	guint            question_serial;

	guint            interval;
	GSource         *tick;
	GSource         *relayout;
	GSource         *redetail;
};

G_DEFINE_TYPE(AiGuiKit, ai_gui_kit, GTK_TYPE_WIDGET)

/* Being taken apart: children that go may still emit, and there is nothing
 * to draw on any more. */
#define GONE(self) g_cancellable_is_cancelled((self)->life)

static void kit_show(AiGuiKit *self, const gchar *page);
static void question_end(AiGuiKit *self, const gchar *verb);

static void
weak_free(gpointer data)
{
	g_weak_ref_clear(data);
	g_free(data);
}

static void
key_help_free(gpointer data)
{
	KeyHelp *help = data;

	g_free(help->key);
	g_free(help->what);
	g_free(help);
}

/* A held source on the loop's context; see "Main contexts" in AGENTS.md. */
static void
drop_source(GSource **source)
{
	if (*source == NULL)
		return;
	g_source_destroy(*source);
	g_clear_pointer(source, g_source_unref);
}

static void
later(GSource **source, GSourceFunc func, gpointer data)
{
	if (*source != NULL)
		return;
	*source = g_idle_source_new();
	g_source_set_callback(*source, func, data, NULL);
	g_source_attach(*source, g_main_context_get_thread_default());
}

gpointer
ai_gui_kit_state(AiGuiKit *self)
{
	return self->state;
}

const AiGuiAct *
ai_gui_kit_get_acts(AiGuiKit *self)
{
	return self->acts;
}

AiGuiWindow *
ai_gui_kit_window(AiGuiKit *self)
{
	return self->window;
}

AiGuiSession *
ai_gui_kit_session(AiGuiKit *self)
{
	return self->session;
}

GCancellable *
ai_gui_kit_get_cancellable(AiGuiKit *self)
{
	return self->life;
}

gboolean
ai_gui_kit_get_wide(AiGuiKit *self)
{
	return self->wide;
}

void
ai_gui_kit_say(AiGuiKit *self, const gchar *format, ...)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	line = ai_gui_plain_line(text);
	if (self->window != NULL)
		ai_gui_window_toast(self->window, "%s", line);
}

/* ---- work ------------------------------------------------------------------ */

/*
 * One piece of work.  It holds the panel weakly: a reference kept by the
 * task could be the last one and would then free a widget on the thread.
 */
typedef struct
{
	GWeakRef        kit;
	GWeakRef        window;
	gboolean        act;
	guint           channel;     /* of a load */
	guint           serial;
	gchar          *doing;
	GCancellable   *cancellable;
	AiGuiWorkFunc   work;
	gpointer        input;
	GDestroyNotify  input_free;
	AiGuiDoneFunc   done;
	GDestroyNotify  result_free;
} Job;

static void
job_free(Job *job)
{
	g_weak_ref_clear(&job->kit);
	g_weak_ref_clear(&job->window);
	if (job->input_free != NULL && job->input != NULL)
		job->input_free(job->input);
	g_clear_object(&job->cancellable);
	g_free(job->doing);
	g_free(job);
}

static void
job_run(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
	Job *job = task_data;
	GError *error = NULL;
	gpointer result = job->work(job->input, cancellable, &error);

	if (error != NULL)
	{
		if (result != NULL && job->result_free != NULL)
			job->result_free(result);
		g_task_return_error(task, error);
	}
	else
		g_task_return_pointer(task, result, job->result_free);
}

/* A strip that an action left goes when it was read, not with the next look. */
static void
strip_clear(AiGuiKit *self)
{
	self->sticky = FALSE;
	gtk_widget_set_visible(self->strip, FALSE);
}

static void
strip_settle(AiGuiKit *self)
{
	if (!self->sticky)
		gtk_widget_set_visible(self->strip, FALSE);
}

static void
on_job(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Job *job = user_data;
	g_autoptr(AiGuiKit) self = g_weak_ref_get(&job->kit);
	g_autoptr(AiGuiWindow) window = g_weak_ref_get(&job->window);
	g_autoptr(GError) error = NULL;
	gpointer answer = g_task_propagate_pointer(G_TASK(result), &error);
	gboolean wanted;

	wanted = self != NULL && !g_cancellable_is_cancelled(self->life) &&
		(job->act ? job->serial == self->act_serial : job->serial == self->load_serials[job->channel]);
	if (wanted)
	{
		g_clear_object(job->act ? &self->acting : &self->loads[job->channel]);
		if (job->act)
			gtk_widget_set_visible(self->doing, FALSE);
		else
			gtk_widget_set_visible(self->spinner, self->loads[0] != NULL || self->loads[1] != NULL);
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			if (job->act)
				ai_gui_kit_say(self, _("Stopped: %s"), job->doing);
		}
		else if (job->done != NULL)
		{
			if (job->act)
				strip_clear(self);
			self->in_act = job->act;
			job->done(self, answer, error);
			self->in_act = FALSE;
		}
		ai_gui_kit_update_acts(self);
	}
	else if (job->act && window != NULL)
	{
		/* The panel was closed while it ran.  What it did still matters. */
		g_autofree gchar *line = error != NULL ? ai_gui_plain_line(error->message) : NULL;

		if (error != NULL)
			ai_gui_window_toast(window, "%s: %s", job->doing, line);
		else
			ai_gui_window_toast(window, _("Done: %s"), job->doing);
	}
	if (answer != NULL && job->result_free != NULL)
		job->result_free(answer);
	job_free(job);
}

static void
job_start(AiGuiKit *self, gboolean act, guint channel, const gchar *doing, guint serial, AiGuiWorkFunc work, gpointer input,
          GDestroyNotify input_free, AiGuiDoneFunc done, GDestroyNotify result_free)
{
	GCancellable *cancellable = act ? self->acting : self->loads[channel];
	Job *job = g_new0(Job, 1);
	g_autoptr(GTask) task = NULL;

	g_weak_ref_init(&job->kit, self);
	g_weak_ref_init(&job->window, self->window);
	job->act = act;
	job->channel = channel;
	job->serial = serial;
	job->doing = g_strdup(doing);
	job->cancellable = g_object_ref(cancellable);
	job->work = work;
	job->input = input;
	job->input_free = input_free;
	job->done = done;
	job->result_free = result_free;
	task = g_task_new(NULL, cancellable, on_job, job);
	g_task_set_task_data(task, job, NULL);
	/* An answer that came is an answer, also after a late cancel. */
	g_task_set_check_cancellable(task, FALSE);
	g_task_run_in_thread(task, job_run);
}

static void
load(AiGuiKit *self, guint channel, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
     AiGuiDoneFunc done, GDestroyNotify result_free)
{
	if (self->loads[channel] != NULL)
		g_cancellable_cancel(self->loads[channel]);
	g_clear_object(&self->loads[channel]);
	self->loads[channel] = g_cancellable_new();
	gtk_widget_set_visible(self->spinner, TRUE);
	job_start(self, FALSE, channel, NULL, ++self->load_serials[channel], work, input, input_free, done, result_free);
}

void
ai_gui_kit_load(AiGuiKit *self, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
                AiGuiDoneFunc done, GDestroyNotify result_free)
{
	load(self, 0, work, input, input_free, done, result_free);
}

void
ai_gui_kit_load_detail(AiGuiKit *self, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
                       AiGuiDoneFunc done, GDestroyNotify result_free)
{
	load(self, 1, work, input, input_free, done, result_free);
}

gboolean
ai_gui_kit_is_acting(AiGuiKit *self)
{
	return self->acting != NULL;
}

gboolean
ai_gui_kit_act(AiGuiKit *self, const gchar *doing, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
               AiGuiDoneFunc done, GDestroyNotify result_free)
{
	g_autofree gchar *line = ai_gui_plain_line(doing);

	if (self->acting != NULL)
	{
		ai_gui_kit_say(self, _("Wait for this to finish first: %s"), gtk_label_get_text(GTK_LABEL(self->doing_text)));
		if (input_free != NULL && input != NULL)
			input_free(input);
		return FALSE;
	}
	self->acting = g_cancellable_new();
	gtk_label_set_text(GTK_LABEL(self->doing_text), line);
	gtk_widget_set_visible(self->doing, TRUE);
	job_start(self, TRUE, 0, line, ++self->act_serial, work, input, input_free, done, result_free);
	ai_gui_kit_update_acts(self);
	return TRUE;
}

static void
on_stop_acting(GtkButton *button, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (self->acting != NULL)
		g_cancellable_cancel(self->acting);
}

/* ---- pages ----------------------------------------------------------------- */

static void
kit_show(AiGuiKit *self, const gchar *page)
{
	if (GONE(self))
		return;
	/* A question stays in front of what arrives behind it. */
	if ((self->question != NULL && strcmp(page, "sheet") != 0) || (self->helping && strcmp(page, "help") != 0))
	{
		self->before = page;
		return;
	}
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), page);
}

static gboolean
showing(AiGuiKit *self, const gchar *page)
{
	return g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->stack)), page) == 0;
}

/* Whether there is something that a message must not take away. */
static gboolean
has_something(AiGuiKit *self)
{
	const gchar *page = self->question != NULL || self->helping ? self->before : gtk_stack_get_visible_child_name(GTK_STACK(self->stack));

	return g_strcmp0(page, "content") == 0 || (g_strcmp0(page, "page") != 0 && self->rows->len > 0);
}

void
ai_gui_kit_show_loading(AiGuiKit *self, const gchar *words)
{
	GtkWidget *spinner;

	if (GONE(self))
		return;
	if (has_something(self))
		return;
	spinner = adw_spinner_new();
	gtk_widget_set_size_request(spinner, 28, 28);
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->page), NULL);
	adw_status_page_set_title(ADW_STATUS_PAGE(self->page), "");
	adw_status_page_set_description(ADW_STATUS_PAGE(self->page), words);
	gtk_widget_set_halign(spinner, GTK_ALIGN_CENTER);
	adw_status_page_set_child(ADW_STATUS_PAGE(self->page), spinner);
	kit_show(self, "page");
}

static void
page_set(AiGuiKit *self, const gchar *icon, const gchar *title, const gchar *body, gboolean retry)
{
	g_autofree gchar *text = ai_gui_plain_text(body);
	g_autofree gchar *escaped = g_markup_escape_text(text, -1);
	GtkWidget *button = NULL;

	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->page), icon);
	adw_status_page_set_title(ADW_STATUS_PAGE(self->page), title);
	/* The description is markup. */
	adw_status_page_set_description(ADW_STATUS_PAGE(self->page), escaped);
	if (retry)
	{
		button = gtk_button_new_with_label(_("Try again"));
		gtk_widget_add_css_class(button, "pill");
		gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
		g_signal_connect_swapped(button, "clicked", G_CALLBACK(ai_gui_kit_refresh), self);
	}
	adw_status_page_set_child(ADW_STATUS_PAGE(self->page), button);
	kit_show(self, "page");
}

void
ai_gui_kit_show_error(AiGuiKit *self, const gchar *message)
{
	if (GONE(self))
		return;
	if (has_something(self) || self->in_act)
	{
		g_autofree gchar *line = ai_gui_plain_line(message);

		self->sticky = self->in_act;
		gtk_button_set_label(GTK_BUTTON(self->strip_button), self->in_act ? _("Read again") : _("Try again"));
		gtk_label_set_text(GTK_LABEL(self->strip_text), line);
		gtk_widget_set_visible(self->strip, TRUE);
		return;
	}
	page_set(self, "dialog-warning-symbolic", _("That did not work"), message, TRUE);
}

static void
rows_clear(AiGuiKit *self)
{
	self->taking = TRUE;
	g_ptr_array_set_size(self->rows, 0);
	g_list_store_remove_all(self->shown);
	self->taking = FALSE;
	self->detail_open = FALSE;
}

void
ai_gui_kit_show_empty(AiGuiKit *self, const gchar *icon, const gchar *title, const gchar *what_to_do)
{
	if (GONE(self))
		return;
	strip_settle(self);
	rows_clear(self);
	page_set(self, icon, title, what_to_do, FALSE);
	ai_gui_kit_update_acts(self);
}

void
ai_gui_kit_show_content(AiGuiKit *self)
{
	if (GONE(self))
		return;
	strip_settle(self);
	kit_show(self, "content");
}

void
ai_gui_kit_set_content(AiGuiKit *self, GtkWidget *content)
{
	if (self->content != NULL)
		gtk_stack_remove(GTK_STACK(self->stack), self->content);
	self->content = content;
	gtk_stack_add_named(GTK_STACK(self->stack), content, "content");
}

static void
slot(GtkWidget *box, GtkWidget *child)
{
	GtkWidget *old = gtk_widget_get_first_child(box);

	if (old != NULL)
		gtk_box_remove(GTK_BOX(box), old);
	if (child != NULL)
		gtk_box_append(GTK_BOX(box), child);
	gtk_widget_set_visible(box, child != NULL);
}

void
ai_gui_kit_set_top(AiGuiKit *self, GtkWidget *top)
{
	slot(self->top, top);
}

void
ai_gui_kit_set_bottom(AiGuiKit *self, GtkWidget *bottom)
{
	slot(self->bottom, bottom);
}

void
ai_gui_kit_set_caption(AiGuiKit *self, const gchar *caption)
{
	g_autofree gchar *line = ai_gui_plain_line(caption);

	if (GONE(self))
		return;
	gtk_label_set_text(GTK_LABEL(self->caption), line);
	gtk_widget_set_tooltip_text(self->caption, line);
}

void
ai_gui_kit_set_filter(AiGuiKit *self, gboolean filter)
{
	g_object_set_data(G_OBJECT(self->filter), "on", GINT_TO_POINTER(filter));
	gtk_widget_set_visible(self->filter, filter);
}

/* ---- the list --------------------------------------------------------------- */

AiGuiRow *
ai_gui_kit_get_selected(AiGuiKit *self)
{
	AiGuiRow *row = gtk_single_selection_get_selected_item(self->selection);

	return row != NULL && row->kind == AI_GUI_ROW_ITEM ? row : NULL;
}

guint
ai_gui_kit_get_n_rows(AiGuiKit *self)
{
	return g_list_model_get_n_items(G_LIST_MODEL(self->shown));
}

AiGuiRow *
ai_gui_kit_get_row(AiGuiKit *self, guint index)
{
	g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->shown), index);

	return row;   /* the list keeps it */
}

/* ---- several at once ---- */

static void
row_show_mark(AiGuiRow *row)
{
	if (row->box == NULL)
		return;
	if (row->marked)
		gtk_widget_add_css_class(row->box, "aip-row-marked");
	else
		gtk_widget_remove_css_class(row->box, "aip-row-marked");
	gtk_accessible_update_state(GTK_ACCESSIBLE(row->box), GTK_ACCESSIBLE_STATE_CHECKED,
	                            row->marked ? GTK_ACCESSIBLE_TRISTATE_TRUE : GTK_ACCESSIBLE_TRISTATE_FALSE, -1);
}

void
ai_gui_kit_set_marks(AiGuiKit *self, gboolean marks)
{
	self->marks = marks;
}

void
ai_gui_kit_mark(AiGuiKit *self, AiGuiRow *row, gboolean marked)
{
	if (!self->marks || row == NULL || row->kind != AI_GUI_ROW_ITEM || row->marked == marked)
		return;
	row->marked = marked;
	row_show_mark(row);
	ai_gui_kit_update_acts(self);
}

guint
ai_gui_kit_get_n_marked(AiGuiKit *self)
{
	guint n = 0;
	guint i;

	for (i = 0; i < self->rows->len; i++)
		n += ((AiGuiRow *)g_ptr_array_index(self->rows, i))->marked;
	return n;
}

GPtrArray *
ai_gui_kit_dup_marked(AiGuiKit *self)
{
	GPtrArray *marked = g_ptr_array_new();
	guint i;

	/* also those the filter hides: they were marked, and the number says so */
	for (i = 0; i < self->rows->len; i++)
		if (((AiGuiRow *)g_ptr_array_index(self->rows, i))->marked)
			g_ptr_array_add(marked, g_ptr_array_index(self->rows, i));
	if (marked->len == 0 && ai_gui_kit_get_selected(self) != NULL)
		g_ptr_array_add(marked, ai_gui_kit_get_selected(self));
	return marked;
}

void
ai_gui_kit_unmark_all(AiGuiKit *self)
{
	guint i;

	for (i = 0; i < self->rows->len; i++)
	{
		AiGuiRow *row = g_ptr_array_index(self->rows, i);

		row->marked = FALSE;
		row_show_mark(row);
	}
	ai_gui_kit_update_acts(self);
}

static gint
row_index(AiGuiKit *self, const gchar *id)
{
	guint n = ai_gui_kit_get_n_rows(self);
	guint i;

	for (i = 0; id != NULL && i < n; i++)
	{
		g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->shown), i);

		if (row->kind == AI_GUI_ROW_ITEM && g_strcmp0(row->id, id) == 0)
			return (gint)i;
	}
	return -1;
}

static void
select_at(AiGuiKit *self, gint at, gboolean scroll)
{
	gtk_single_selection_set_selected(self->selection, at < 0 ? GTK_INVALID_LIST_POSITION : (guint)at);
	if (at >= 0 && scroll)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), (guint)at, GTK_LIST_SCROLL_NONE, NULL);
}

/* The item at @from or the next one in @step's direction. */
static gint
item_near(AiGuiKit *self, gint from, gint step)
{
	gint n = (gint)ai_gui_kit_get_n_rows(self);

	for (; from >= 0 && from < n; from += step)
	{
		g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->shown), (guint)from);

		if (row->kind == AI_GUI_ROW_ITEM)
			return from;
	}
	return -1;
}

gboolean
ai_gui_kit_select(AiGuiKit *self, const gchar *id)
{
	gint at = row_index(self, id);

	if (at < 0)
		return FALSE;
	select_at(self, at, TRUE);
	return TRUE;
}

static gboolean
row_matches(AiGuiRow *row, const gchar *needle)
{
	g_autofree gchar *all = g_strjoin("\n", row->title != NULL ? row->title : "", row->subtitle != NULL ? row->subtitle : "",
	                                  row->badge != NULL ? row->badge : "", NULL);
	g_autofree gchar *folded = g_utf8_casefold(all, -1);
	g_auto(GStrv) words = g_strsplit(needle, " ", -1);
	guint i;

	for (i = 0; words[i] != NULL; i++)
		if (*words[i] != '\0' && strstr(folded, words[i]) == NULL)
			return FALSE;
	return TRUE;
}

/* Puts the rows that pass the filter in the list, changing as little of it
 * as there is to change: a list that is replaced jumps and blinks. */
static void
rows_apply(AiGuiKit *self, gboolean keep)
{
	g_autoptr(GPtrArray) wanted = g_ptr_array_new();
	g_autofree gchar *needle = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(self->filter)), -1);
	AiGuiRow *selected = ai_gui_kit_get_selected(self);
	g_autofree gchar *id = selected != NULL ? g_strdup(selected->id) : NULL;
	guint was = gtk_single_selection_get_selected(self->selection);
	guint old = ai_gui_kit_get_n_rows(self);
	guint head = 0, tail = 0, i;
	AiGuiRow *heading = NULL;
	gint at;

	for (i = 0; i < self->rows->len; i++)
	{
		AiGuiRow *row = g_ptr_array_index(self->rows, i);

		if (row->kind == AI_GUI_ROW_HEADING)
		{
			heading = row;
			continue;
		}
		if (*needle != '\0' && !row_matches(row, needle))
			continue;
		if (heading != NULL)
			g_ptr_array_add(wanted, heading);
		heading = NULL;
		g_ptr_array_add(wanted, row);
	}

	while (head < old && head < wanted->len)
	{
		g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->shown), head);

		if (row != g_ptr_array_index(wanted, head))
			break;
		head++;
	}
	while (tail < old - head && tail < wanted->len - head)
	{
		g_autoptr(AiGuiRow) row = g_list_model_get_item(G_LIST_MODEL(self->shown), old - 1 - tail);

		if (row != g_ptr_array_index(wanted, wanted->len - 1 - tail))
			break;
		tail++;
	}
	self->taking = TRUE;
	if (head + tail < old || head + tail < wanted->len)
		g_list_store_splice(self->shown, head, old - head - tail, wanted->pdata + head, wanted->len - head - tail);
	at = row_index(self, id);
	if (at < 0)
	{
		gint near = was == GTK_INVALID_LIST_POSITION ? 0 : (gint)MIN(was, wanted->len > 0 ? wanted->len - 1 : 0);

		at = item_near(self, near, 1);
		if (at < 0)
			at = item_near(self, near, -1);
	}
	select_at(self, at, !keep);
	self->taking = FALSE;
}

void
ai_gui_kit_take_rows(AiGuiKit *self, GPtrArray *rows)
{
	g_autoptr(GHashTable) known = g_hash_table_new(g_str_hash, g_str_equal);
	AiGuiRow *selected = ai_gui_kit_get_selected(self);
	g_autoptr(AiGuiRow) was = selected != NULL ? g_object_ref(selected) : NULL;
	guint i;

	for (i = 0; i < self->rows->len; i++)
	{
		AiGuiRow *row = g_ptr_array_index(self->rows, i);

		g_hash_table_insert(known, row->id != NULL ? row->id : row->title, row);
	}
	/* A row that reads the same stays the row it was, with the new data. */
	for (i = 0; i < rows->len; i++)
	{
		AiGuiRow *row = g_ptr_array_index(rows, i);
		AiGuiRow *before = g_hash_table_lookup(known, row->id != NULL ? row->id : row->title);

		if (before != NULL)
			row->marked = before->marked;
		if (before == NULL || !row_looks_like(before, row))
			continue;
		g_hash_table_remove(known, row->id != NULL ? row->id : row->title);
		ai_gui_row_set_data(before, row->data, row->data_free);
		row->data = NULL;
		row->data_free = NULL;
		rows->pdata[i] = g_object_ref(before);
		g_object_unref(row);
	}
	g_hash_table_remove_all(known);
	g_ptr_array_unref(self->rows);
	self->rows = rows;
	g_ptr_array_set_free_func(rows, g_object_unref);
	strip_settle(self);
	rows_apply(self, TRUE);
	kit_show(self, "list");
	if (ai_gui_kit_get_selected(self) != was || was == NULL)
		ai_gui_kit_update_detail(self);
	ai_gui_kit_update_acts(self);
}

static void
on_filter_changed(GtkSearchEntry *entry, gpointer user_data)
{
	AiGuiKit *self = user_data;

	rows_apply(self, FALSE);
	ai_gui_kit_update_acts(self);
	ai_gui_kit_update_detail(self);
}

static void
focus_list(AiGuiKit *self)
{
	guint at = gtk_single_selection_get_selected(self->selection);

	if (at != GTK_INVALID_LIST_POSITION)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), at, GTK_LIST_SCROLL_FOCUS, NULL);
	else
		gtk_widget_grab_focus(self->list);
}

static gboolean
on_filter_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (keyval == GDK_KEY_Escape)
	{
		gtk_editable_set_text(GTK_EDITABLE(self->filter), "");
		focus_list(self);
		return TRUE;
	}
	if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter || keyval == GDK_KEY_Down)
	{
		focus_list(self);
		return TRUE;
	}
	return FALSE;
}

/* The widgets of a row, in its list item. */
typedef struct
{
	GtkWidget *box;
	GtkWidget *icon;
	GtkWidget *title;
	GtkWidget *subtitle;
	GtkWidget *meta;
	GtkWidget *first_badge;
	GtkWidget *second_badge;
	GtkWidget *second;
} RowWidgets;

static GtkWidget *
row_label(const gchar *css)
{
	GtkWidget *label = gtk_label_new(NULL);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_single_line_mode(GTK_LABEL(label), TRUE);
	gtk_widget_add_css_class(label, css);
	return label;
}

static void
on_row_pressed(GtkGestureClick *gesture, gint n, gdouble x, gdouble y, gpointer user_data)
{
	GtkWidget *box = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	AiGuiKit *self = (AiGuiKit *)gtk_widget_get_ancestor(box, AI_GUI_TYPE_KIT);
	AiGuiRow *row = gtk_list_item_get_item(GTK_LIST_ITEM(user_data));

	if (self == NULL || !self->marks || row == NULL ||
	    !(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture)) & GDK_CONTROL_MASK))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	/* the one that was chosen before is the first of them */
	if (ai_gui_kit_get_n_marked(self) == 0 && ai_gui_kit_get_selected(self) != row)
		ai_gui_kit_mark(self, ai_gui_kit_get_selected(self), TRUE);
	ai_gui_kit_mark(self, row, !row->marked);
}

static void
on_row_unbind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	AiGuiRow *row = gtk_list_item_get_item(GTK_LIST_ITEM(object));
	RowWidgets *w = g_object_get_data(object, "widgets");

	if (row != NULL && row->box == w->box)
		row->box = NULL;
}

static void
on_row_setup(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	GtkListItem *item = GTK_LIST_ITEM(object);
	RowWidgets *w = g_new0(RowWidgets, 1);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *first = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	w->box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(w->box, "aip-row");
	w->icon = gtk_image_new();
	gtk_widget_set_valign(w->icon, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(w->box), w->icon);
	gtk_widget_set_valign(lines, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(w->box), lines);

	w->title = row_label("aip-row-title");
	gtk_widget_set_hexpand(w->title, TRUE);
	gtk_box_append(GTK_BOX(first), w->title);
	w->meta = gtk_label_new(NULL);
	gtk_widget_add_css_class(w->meta, "aip-row-meta");
	gtk_box_append(GTK_BOX(first), w->meta);
	w->first_badge = ai_gui_badge_new("", AI_GUI_TONE_NONE);
	gtk_box_append(GTK_BOX(first), w->first_badge);
	gtk_box_append(GTK_BOX(lines), first);

	w->second = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	w->subtitle = row_label("aip-row-subtitle");
	gtk_widget_set_hexpand(w->subtitle, TRUE);
	gtk_box_append(GTK_BOX(w->second), w->subtitle);
	w->second_badge = ai_gui_badge_new("", AI_GUI_TONE_NONE);
	gtk_box_append(GTK_BOX(w->second), w->second_badge);
	gtk_box_append(GTK_BOX(lines), w->second);

	{
		GtkGesture *press = gtk_gesture_click_new();

		gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(press), GTK_PHASE_CAPTURE);
		g_signal_connect(press, "pressed", G_CALLBACK(on_row_pressed), item);
		gtk_widget_add_controller(w->box, GTK_EVENT_CONTROLLER(press));
	}
	gtk_list_item_set_child(item, w->box);
	g_object_set_data_full(G_OBJECT(item), "widgets", w, g_free);
}

static void
on_row_bind(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
	GtkListItem *item = GTK_LIST_ITEM(object);
	RowWidgets *w = g_object_get_data(object, "widgets");
	AiGuiRow *row = gtk_list_item_get_item(item);
	gboolean heading = row->kind == AI_GUI_ROW_HEADING;
	gboolean second = row->subtitle != NULL;
	g_autofree gchar *spoken = NULL;

	gtk_list_item_set_selectable(item, !heading);
	gtk_list_item_set_activatable(item, !heading);
	gtk_list_item_set_focusable(item, !heading);
	gtk_label_set_text(GTK_LABEL(w->title), row->title);
	gtk_label_set_text(GTK_LABEL(w->subtitle), second ? row->subtitle : "");
	gtk_widget_set_visible(w->second, second);
	gtk_label_set_text(GTK_LABEL(w->meta), row->meta != NULL ? row->meta : "");
	gtk_widget_set_visible(w->meta, row->meta != NULL);
	gtk_widget_set_visible(w->first_badge, row->badge != NULL && !second);
	gtk_widget_set_visible(w->second_badge, row->badge != NULL && second);
	gtk_label_set_text(GTK_LABEL(second ? w->second_badge : w->first_badge), row->badge != NULL ? row->badge : "");
	set_tone(second ? w->second_badge : w->first_badge, row->badge_tone);
	gtk_image_set_from_icon_name(GTK_IMAGE(w->icon), row->icon);
	gtk_widget_set_visible(w->icon, row->icon != NULL);
	set_tone(w->icon, row->tone);
	gtk_widget_set_margin_start(w->box, (gint)row->depth * 16);
	if (heading)
		gtk_widget_add_css_class(w->box, "aip-row-heading");
	else
		gtk_widget_remove_css_class(w->box, "aip-row-heading");
	if (row->mono)
		gtk_widget_add_css_class(w->title, "monospace");
	else
		gtk_widget_remove_css_class(w->title, "monospace");
	gtk_widget_set_opacity(w->box, row->dim ? 0.6 : 1.0);
	gtk_widget_set_tooltip_text(w->title, row->title);
	/* What a screen reader says of the row: all of it, in reading order. */
	spoken = g_strjoin(", ", row->title, row->badge != NULL ? row->badge : row->subtitle,
	                   row->badge != NULL ? row->subtitle : NULL, NULL);
	gtk_list_item_set_accessible_label(item, spoken);
	row->box = w->box;
	row_show_mark(row);
}

static void
on_activate(GtkListView *list, guint position, gpointer user_data)
{
	AiGuiKit *self = user_data;

	select_at(self, (gint)position, FALSE);
	ai_gui_kit_key(GTK_WIDGET(self), "RET");
}

/* ---- details ---------------------------------------------------------------- */

static void
detail_set(AiGuiKit *self, GtkWidget *child)
{
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->detail_scroll), child);
	gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->detail_scroll)), 0.0);
}

/* Beside the list when there is room, over it when it was opened. */
static void
detail_place(AiGuiKit *self)
{
	gboolean on = self->detail != NULL && ai_gui_kit_get_selected(self) != NULL;

	if (!on)
		self->detail_open = FALSE;
	gtk_widget_set_visible(self->detail_scroll, on && (self->wide || self->detail_open));
	gtk_widget_set_visible(self->list_box, self->wide || !self->detail_open);
	if (self->question == NULL && showing(self, "list"))
		kit_show(self, "list");
}

static gboolean
on_redetail(gpointer user_data)
{
	AiGuiKit *self = user_data;
	AiGuiRow *row = ai_gui_kit_get_selected(self);

	g_clear_pointer(&self->redetail, g_source_unref);
	detail_place(self);
	if (self->detail == NULL || !gtk_widget_get_visible(self->detail_scroll))
		return G_SOURCE_REMOVE;
	detail_set(self, row != NULL ? self->detail(self, row) : NULL);
	return G_SOURCE_REMOVE;
}

void
ai_gui_kit_update_detail(AiGuiKit *self)
{
	if (GONE(self))
		return;
	later(&self->redetail, on_redetail, self);
}

void
ai_gui_kit_set_detail(AiGuiKit *self, AiGuiDetailFunc func)
{
	self->detail = func;
	ai_gui_kit_update_detail(self);
}

static void
detail_close(AiGuiKit *self)
{
	self->detail_open = FALSE;
	detail_place(self);
	focus_list(self);
}

static void
on_selected(GObject *object, GParamSpec *pspec, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (self->taking)
		return;
	ai_gui_kit_update_acts(self);
	ai_gui_kit_update_detail(self);
}

/* ---- actions ---------------------------------------------------------------- */

static gchar *
act_tooltip(const AiGuiAct *act, const gchar *why)
{
	if (why != NULL)
		return g_strdup_printf("%s: %s", _(act->label), why);
	return act->key != NULL ? g_strdup_printf("%s (%s)", _(act->label), act->key) : g_strdup(_(act->label));
}

static void
act_run(AiGuiKit *self, const AiGuiAct *act)
{
	gboolean panel = (act->flags & AI_GUI_ACT_PANEL) != 0;
	AiGuiRow *row = ai_gui_kit_get_selected(self);
	g_autoptr(AiGuiRow) held = row != NULL ? g_object_ref(row) : NULL;
	g_autoptr(AiGuiKit) alive = g_object_ref(self);
	g_autofree gchar *why = NULL;

	if (!panel && row == NULL)
	{
		ai_gui_kit_say(self, _("Select a row first"));
		return;
	}
	why = act->why_not != NULL ? act->why_not(self, row) : NULL;
	if (why != NULL)
	{
		if (*why != '\0')
			ai_gui_kit_say(self, "%s: %s", _(act->label), why);
		return;
	}
	act->run(self, row);
}

static void
on_act_clicked(GtkButton *button, gpointer user_data)
{
	AiGuiKit *self = user_data;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	const AiGuiAct *act = g_object_get_data(G_OBJECT(button), "act");

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	act_run(self, act);
}

static GtkWidget *
act_button(AiGuiKit *self, const AiGuiAct *act, gboolean icon_only, const gchar *why)
{
	g_autofree gchar *tip = act_tooltip(act, why);
	GtkWidget *button = gtk_button_new();

	if (icon_only)
	{
		gtk_button_set_icon_name(GTK_BUTTON(button), act->icon);
		gtk_widget_add_css_class(button, "flat");
		gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, _(act->label), -1);
	}
	else
	{
		gtk_button_set_label(GTK_BUTTON(button), _(act->label));
		gtk_button_set_can_shrink(GTK_BUTTON(button), TRUE);
		gtk_widget_add_css_class(button, "aip-act");
	}
	if (act->flags & AI_GUI_ACT_DANGER)
		gtk_widget_add_css_class(button, "aip-act-danger");
	gtk_widget_set_tooltip_text(button, tip);
	gtk_widget_set_sensitive(button, why == NULL);
	g_object_set_data(G_OBJECT(button), "act", (gpointer)act);
	g_signal_connect(button, "clicked", G_CALLBACK(on_act_clicked), self);
	return button;
}

/* The ones without a button of their own, with their keys. */
static void
menu_fill(GtkMenuButton *button, gpointer user_data)
{
	AiGuiKit *self = user_data;
	gboolean panel = GTK_WIDGET(button) == self->head_menu;
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	AiGuiRow *row = ai_gui_kit_get_selected(self);
	const AiGuiAct *act;

	gtk_widget_add_css_class(popover, "menu");
	for (act = self->acts; act != NULL && act->label != NULL; act++)
	{
		g_autofree gchar *why = NULL;
		GtkWidget *item, *line, *label;

		if (((act->flags & AI_GUI_ACT_PANEL) != 0) != panel || (!panel && row == NULL))
			continue;
		why = act->why_not != NULL ? act->why_not(self, row) : NULL;
		if (why != NULL && *why == '\0')
			continue;
		item = act_button(self, act, FALSE, why);
		line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 24);
		label = gtk_label_new(_(act->label));
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_widget_set_hexpand(label, TRUE);
		gtk_box_append(GTK_BOX(line), label);
		if (act->key != NULL)
		{
			GtkWidget *key = gtk_label_new(act->key);

			gtk_widget_add_css_class(key, "aip-key");
			gtk_box_append(GTK_BOX(line), key);
		}
		gtk_button_set_child(GTK_BUTTON(item), line);
		gtk_widget_remove_css_class(item, "aip-act");
		gtk_widget_add_css_class(item, "flat");
		gtk_widget_add_css_class(item, "aip-menu-item");
		gtk_box_append(GTK_BOX(box), item);
	}
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_menu_button_set_popover(button, popover);
}

static GtkWidget *
menu_button_new(AiGuiKit *self, const gchar *tip)
{
	GtkWidget *button = gtk_menu_button_new();

	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "view-more-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, tip);
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(button), menu_fill, self, NULL);
	return button;
}

static void
box_clear(GtkWidget *box)
{
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

void
ai_gui_kit_update_acts(AiGuiKit *self)
{
	AiGuiRow *row = ai_gui_kit_get_selected(self);
	const AiGuiAct *act;
	guint buttons = 0, rest = 0, head_rest = 0;

	if (GONE(self))
		return;
	box_clear(self->head_acts);
	box_clear(self->bar);
	for (act = self->acts; act != NULL && act->label != NULL; act++)
	{
		gboolean panel = (act->flags & AI_GUI_ACT_PANEL) != 0;
		gboolean primary = (act->flags & AI_GUI_ACT_PRIMARY) != 0;
		g_autofree gchar *why = NULL;

		if (!panel && row == NULL)
			continue;
		why = act->why_not != NULL ? act->why_not(self, row) : NULL;
		if (why != NULL && *why == '\0')
			continue;
		if (panel && primary)
			gtk_box_append(GTK_BOX(self->head_acts), act_button(self, act, TRUE, why));
		else if (panel)
			head_rest++;
		else if (primary && buttons < 3)
		{
			gtk_box_append(GTK_BOX(self->bar), act_button(self, act, FALSE, why));
			buttons++;
		}
		else
			rest++;
	}
	gtk_widget_set_visible(self->head_menu, head_rest > 0);
	if (rest > 0)
	{
		GtkWidget *space = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		gtk_widget_set_hexpand(space, TRUE);
		gtk_box_append(GTK_BOX(self->bar), space);
		gtk_box_append(GTK_BOX(self->bar), menu_button_new(self, _("More about this row (.)")));
	}
	/* While a question or the keys are on screen it is about neither. */
	gtk_widget_set_visible(self->bar, buttons + rest > 0 && self->question == NULL && !self->helping);
}

void
ai_gui_kit_run_act(AiGuiKit *self, const gchar *key)
{
	const AiGuiAct *act;

	for (act = self->acts; act != NULL && act->label != NULL; act++)
		if (g_strcmp0(act->key, key) == 0)
		{
			act_run(self, act);
			return;
		}
}

/* ---- questions -------------------------------------------------------------- */

typedef struct
{
	GWeakRef        kit;
	guint           serial;      /* of the question, or 0 */
	AiGuiAskFunc    func;
	gpointer        data;
	GDestroyNotify  data_free;
} Ask;

static void
ask_free(gpointer data)
{
	Ask *ask = data;
	g_autoptr(AiGuiKit) self = g_weak_ref_get(&ask->kit);

	/* The minibuffer was left without an answer: the sheet goes too. */
	if (ask->serial != 0 && self != NULL && self->question != NULL && self->question->serial == ask->serial)
		question_end(self, NULL);
	if (ask->data_free != NULL && ask->data != NULL)
		ask->data_free(ask->data);
	g_weak_ref_clear(&ask->kit);
	g_free(ask);
}

static void
on_asked(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	Ask *ask = user_data;
	g_autoptr(AiGuiKit) self = g_weak_ref_get(&ask->kit);

	if (self == NULL || g_cancellable_is_cancelled(self->life))
		return;
	if (ask->serial != 0)
	{
		if (self->question != NULL && self->question->serial == ask->serial)
			question_end(self, g_strcmp0(value, "yes") == 0 ? self->question->verb
			             : g_strcmp0(value, "other") == 0 ? self->question->other : NULL);
		return;
	}
	/* NULL: the person left without an answer. */
	if (value != NULL)
		ask->func(self, value, ask->data);
}

static Ask *
ask_new(AiGuiKit *self, guint serial, AiGuiAskFunc func, gpointer data, GDestroyNotify data_free)
{
	Ask *ask = g_new0(Ask, 1);

	g_weak_ref_init(&ask->kit, self);
	ask->serial = serial;
	ask->func = func;
	ask->data = data;
	ask->data_free = data_free;
	return ask;
}

static AiMinibuffer *
kit_minibuffer(AiGuiKit *self)
{
	return self->window != NULL ? ai_gui_window_get_minibuffer(self->window) : NULL;
}

void
ai_gui_kit_ask(AiGuiKit *self, const gchar *name, const gchar *prompt, const gchar *initial, GList *candidates,
               gboolean require_match, const gchar *note, AiGuiAskFunc func, gpointer data, GDestroyNotify data_free)
{
	AiMinibuffer *minibuffer = kit_minibuffer(self);

	if (minibuffer == NULL)
	{
		g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
		if (data_free != NULL && data != NULL)
			data_free(data);
		return;
	}
	ai_minibuffer_read(minibuffer, name, prompt, initial, candidates, require_match, on_asked,
	                   ask_new(self, 0, func, data, data_free), ask_free);
	/* taken, and the minibuffer has copies */
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
	if (note != NULL)
		ai_minibuffer_set_note(minibuffer, note);
}

/* Ends the question on screen; @verb is the answer, NULL for none. */
static void
question_end(AiGuiKit *self, const gchar *verb)
{
	Question *question = g_steal_pointer(&self->question);
	AiMinibuffer *minibuffer = kit_minibuffer(self);
	g_autoptr(AiGuiKit) alive = g_object_ref(self);
	g_autofree gchar *answer = NULL;

	if (question == NULL)
		return;
	if (question->text != NULL && verb != NULL)
	{
		GtkTextIter start, end;

		gtk_text_buffer_get_bounds(question->text, &start, &end);
		answer = gtk_text_buffer_get_text(question->text, &start, &end, FALSE);
	}
	else
		answer = g_strdup(verb);
	/* It asks the same thing; with the question gone its leaving is silent. */
	if (minibuffer != NULL && g_strcmp0(ai_minibuffer_get_name(minibuffer), "panel-confirm") == 0 &&
	    ai_minibuffer_get_state(minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_cancel(minibuffer);
	kit_show(self, self->before != NULL ? self->before : "page");
	self->before = NULL;
	box_clear(self->sheet);
	ai_gui_kit_update_acts(self);
	if (answer != NULL && !g_cancellable_is_cancelled(self->life))
		question->func(self, answer, question->data);
	if (question->data_free != NULL && question->data != NULL)
		question->data_free(question->data);
	g_free(question->verb);
	g_free(question->other);
	g_free(question);
	if (!g_cancellable_is_cancelled(self->life) && showing(self, "list"))
		focus_list(self);
}

static void
on_sheet_cancel(GtkButton *button, gpointer user_data)
{
	question_end(user_data, NULL);
}

static void
on_sheet_yes(GtkButton *button, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (self->question != NULL)
		question_end(self, self->question->verb);
}

static void
on_sheet_other(GtkButton *button, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (self->question != NULL)
		question_end(self, self->question->other);
}

static gboolean
on_sheet_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if (keyval == GDK_KEY_Escape)
	{
		question_end(self, NULL);
		return TRUE;
	}
	if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && (state & GDK_CONTROL_MASK) != 0 &&
	    self->question != NULL && self->question->text != NULL)
	{
		question_end(self, self->question->verb);
		return TRUE;
	}
	return FALSE;
}

static void
help_end(AiGuiKit *self)
{
	const gchar *page = self->before;

	if (!self->helping)
		return;
	self->helping = FALSE;
	self->before = NULL;
	kit_show(self, page != NULL ? page : "page");
	ai_gui_kit_update_acts(self);
}

static void
question_begin(AiGuiKit *self, const gchar *title, const gchar *verb, const gchar *other, AiGuiAskFunc func,
               gpointer data, GDestroyNotify data_free)
{
	GtkWidget *label;

	if (self->question != NULL)
		question_end(self, NULL);
	help_end(self);
	self->question = g_new0(Question, 1);
	self->question->serial = ++self->question_serial;
	self->question->func = func;
	self->question->data = data;
	self->question->data_free = data_free;
	self->question->verb = g_strdup(verb);
	self->question->other = g_strdup(other);
	self->before = gtk_stack_get_visible_child_name(GTK_STACK(self->stack));
	box_clear(self->sheet);
	label = gtk_label_new(title);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(label, "title-4");
	gtk_box_append(GTK_BOX(self->sheet), label);
}

static void
question_buttons(AiGuiKit *self, gboolean danger)
{
	GtkWidget *flow = adw_wrap_box_new();
	GtkWidget *cancel = gtk_button_new_with_label(_("Cancel"));
	GtkWidget *yes = gtk_button_new_with_label(self->question->verb);

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(flow), 8);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(flow), 8);
	adw_wrap_box_set_align(ADW_WRAP_BOX(flow), 1.0f);
	g_signal_connect(cancel, "clicked", G_CALLBACK(on_sheet_cancel), self);
	adw_wrap_box_append(ADW_WRAP_BOX(flow), cancel);
	if (self->question->other != NULL)
	{
		GtkWidget *other = gtk_button_new_with_label(self->question->other);

		g_signal_connect(other, "clicked", G_CALLBACK(on_sheet_other), self);
		adw_wrap_box_append(ADW_WRAP_BOX(flow), other);
	}
	gtk_widget_add_css_class(yes, danger ? "destructive-action" : "suggested-action");
	g_signal_connect(yes, "clicked", G_CALLBACK(on_sheet_yes), self);
	adw_wrap_box_append(ADW_WRAP_BOX(flow), yes);
	gtk_box_append(GTK_BOX(self->sheet), flow);
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "sheet");
	gtk_widget_set_visible(self->bar, FALSE);
	/* Never on the button that does it. */
	gtk_widget_grab_focus(cancel);
}

void
ai_gui_kit_confirm_either(AiGuiKit *self, const gchar *title, const gchar *detail, const gchar *verb,
                          const gchar *other, gboolean danger, AiGuiAskFunc func, gpointer data, GDestroyNotify data_free)
{
	AiMinibuffer *minibuffer = kit_minibuffer(self);

	question_begin(self, title, verb, other, func, data, data_free);
	{
		GtkWidget *scroll = gtk_scrolled_window_new();
		GtkWidget *page = ai_gui_card_page();
		GtkWidget *card = ai_gui_card_new(page, NULL);

		{
			/* It is decided on by what it says: nothing in it may hide. */
			g_autofree gchar *valid = g_utf8_make_valid(detail != NULL ? detail : "", -1);
			g_autofree gchar *visible = ai_visible_text(valid, AI_VISIBLE_PROSE, NULL);

			ai_gui_card_text(card, visible, FALSE, FALSE);
		}
		gtk_widget_set_margin_start(page, 2);
		gtk_widget_set_margin_end(page, 2);
		gtk_widget_set_margin_top(page, 2);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), page);
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
		gtk_box_append(GTK_BOX(self->sheet), scroll);
	}
	question_buttons(self, danger);
	if (minibuffer != NULL)
	{
		GList *candidates = NULL;
		g_autofree gchar *prompt = g_strdup_printf("%s ", title);

		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PLAIN, _("Cancel"), _("change nothing"), "no"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, verb, NULL, "yes"));
		if (other != NULL)
			candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, other, NULL, "other"));
		ai_minibuffer_read(minibuffer, "panel-confirm", prompt, NULL, candidates, TRUE, on_asked,
		                   ask_new(self, self->question->serial, NULL, NULL, NULL), ask_free);
		g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
	}
}

void
ai_gui_kit_confirm(AiGuiKit *self, const gchar *title, const gchar *detail, const gchar *verb, gboolean danger,
                   AiGuiAskFunc func, gpointer data, GDestroyNotify data_free)
{
	ai_gui_kit_confirm_either(self, title, detail, verb, NULL, danger, func, data, data_free);
}

void
ai_gui_kit_write(AiGuiKit *self, const gchar *title, const gchar *hint, const gchar *initial, const gchar *verb,
                 AiGuiAskFunc func, gpointer data, GDestroyNotify data_free)
{
	GtkWidget *view, *scroll, *label;
	GtkEventController *keys;

	question_begin(self, title, verb, NULL, func, data, data_free);
	view = gtk_text_view_new();
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 10);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 10);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 12);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 12);
	gtk_accessible_update_property(GTK_ACCESSIBLE(view), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
	self->question->text = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
	if (initial != NULL)
		gtk_text_buffer_set_text(self->question->text, initial, -1);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_sheet_key), self);
	gtk_widget_add_controller(view, keys);
	scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_add_css_class(scroll, "card");
	gtk_widget_add_css_class(scroll, "aip-write");
	gtk_widget_set_size_request(scroll, -1, 130);
	gtk_widget_set_vexpand(scroll, TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 360);
	gtk_box_append(GTK_BOX(self->sheet), scroll);
	label = gtk_label_new(hint);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_widget_add_css_class(label, "aip-row-subtitle");
	gtk_box_append(GTK_BOX(self->sheet), label);
	question_buttons(self, FALSE);
	gtk_widget_grab_focus(view);
}

/* ---- keys ------------------------------------------------------------------- */

static void
card_key(GtkWidget *card, const gchar *key, const gchar *what)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *left = gtk_label_new(key), *right = gtk_label_new(what);

	gtk_widget_add_css_class(row, "aip-card-row");
	gtk_label_set_xalign(GTK_LABEL(left), 0.0f);
	gtk_label_set_width_chars(GTK_LABEL(left), 9);
	gtk_label_set_wrap(GTK_LABEL(left), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(left), 9);
	gtk_widget_add_css_class(left, "aip-key");
	gtk_label_set_xalign(GTK_LABEL(right), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(right), TRUE);
	gtk_widget_set_hexpand(right, TRUE);
	gtk_box_append(GTK_BOX(row), left);
	gtk_box_append(GTK_BOX(row), right);
	gtk_box_append(GTK_BOX(card), row);
}

static void
help_show(AiGuiKit *self)
{
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card;
	const AiGuiAct *act;
	guint i;

	card = ai_gui_card_new(page, _("Keys of this panel"));
	for (act = self->acts; act != NULL && act->label != NULL; act++)
		if (act->key != NULL)
			card_key(card, act->key, _(act->label));
	for (i = 0; i < self->key_help->len; i++)
	{
		KeyHelp *help = g_ptr_array_index(self->key_help, i);

		card_key(card, help->key, help->what);
	}
	card = ai_gui_card_new(page, _("Every panel"));
	if (self->content == NULL)
		card_key(card, "j k  g G", _("next and previous, first and last"));
	if (self->marks)
		card_key(card, "m", _("mark several; also Ctrl and a click; ESC ends it"));
	if (g_object_get_data(G_OBJECT(self->filter), "on") != NULL)
		card_key(card, "/", _("filter; ESC empties it"));
	card_key(card, ".", _("choose an action in the minibuffer"));
	card_key(card, "F5", _("read again"));
	card_key(card, "ESC", _("back"));
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->help), page);
	self->before = gtk_stack_get_visible_child_name(GTK_STACK(self->stack));
	self->helping = TRUE;
	gtk_widget_set_visible(self->bar, FALSE);
	kit_show(self, "help");
}

static void
on_act_chosen(AiGuiKit *self, const gchar *value, gpointer data)
{
	guint64 index = g_ascii_strtoull(value, NULL, 10);

	act_run(self, &self->acts[index]);
}

static void
acts_ask(AiGuiKit *self)
{
	AiGuiRow *row = ai_gui_kit_get_selected(self);
	GList *candidates = NULL;
	guint i;

	for (i = 0; self->acts != NULL && self->acts[i].label != NULL; i++)
	{
		const AiGuiAct *act = &self->acts[i];
		g_autofree gchar *why = NULL;
		g_autofree gchar *value = g_strdup_printf("%u", i);
		AiCandidate *candidate;

		if (!(act->flags & AI_GUI_ACT_PANEL) && row == NULL)
			continue;
		why = act->why_not != NULL ? act->why_not(self, row) : NULL;
		if (why != NULL && *why == '\0')
			continue;
		candidate = ai_candidate_new(AI_CANDIDATE_ACTION, _(act->label), act->key, value);
		if (why != NULL)
			ai_candidate_set_disabled_reason(candidate, why);
		candidates = g_list_append(candidates, candidate);
	}
	if (candidates == NULL)
		return;
	ai_gui_kit_ask(self, "panel-action", row != NULL ? row->title : _("Action"), NULL, candidates, TRUE, NULL,
	               on_act_chosen, NULL, NULL);
}

static void
move_by(AiGuiKit *self, gint step)
{
	guint at = gtk_single_selection_get_selected(self->selection);
	gint to = at == GTK_INVALID_LIST_POSITION ? 0 : (gint)at + step;
	gint n = (gint)ai_gui_kit_get_n_rows(self);

	if (n == 0)
		return;
	to = CLAMP(to, 0, n - 1);
	at = (guint)item_near(self, to, step < 0 ? -1 : 1);
	if ((gint)at < 0)
		at = (guint)item_near(self, to, step < 0 ? 1 : -1);
	if ((gint)at >= 0)
		gtk_list_view_scroll_to(GTK_LIST_VIEW(self->list), at, GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS, NULL);
}

static void
scroll_detail(AiGuiKit *self, gdouble pages)
{
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->detail_scroll));

	gtk_adjustment_set_value(adjustment, gtk_adjustment_get_value(adjustment) +
	                         pages * gtk_adjustment_get_page_size(adjustment));
}

gboolean
ai_gui_kit_key(GtkWidget *panel, const gchar *key)
{
	AiGuiKit *self = AI_GUI_KIT(panel);
	const AiGuiAct *act;

	if (self->question != NULL)
	{
		if (strcmp(key, "ESC") == 0 || strcmp(key, "C-g") == 0)
		{
			question_end(self, NULL);
			return TRUE;
		}
		return FALSE;   /* Tab and the buttons are GTK's */
	}
	if (self->helping)
	{
		help_end(self);
		return TRUE;
	}
	if (self->key_hook != NULL && self->key_hook(self, key))
		return TRUE;
	if (self->detail_open && !self->wide)
	{
		if (strcmp(key, "ESC") == 0 || strcmp(key, "h") == 0 || strcmp(key, "Left") == 0 || strcmp(key, "DEL") == 0)
		{
			detail_close(self);
			return TRUE;
		}
		if (strcmp(key, "j") == 0 || strcmp(key, "Down") == 0 || strcmp(key, "k") == 0 || strcmp(key, "Up") == 0)
		{
			scroll_detail(self, key[0] == 'j' || key[0] == 'D' ? 0.15 : -0.15);
			return TRUE;
		}
	}
	for (act = self->acts; act != NULL && act->label != NULL; act++)
	{
		g_autofree gchar *why = NULL;

		if (g_strcmp0(act->key, key) != 0)
			continue;
		/* A key may have a second meaning where the first makes none. */
		why = act->why_not != NULL ? act->why_not(self, ai_gui_kit_get_selected(self)) : NULL;
		if (why != NULL && *why == '\0')
			continue;
		act_run(self, act);
		return TRUE;
	}
	if (strcmp(key, "?") == 0)
		help_show(self);
	else if (strcmp(key, ".") == 0)
		acts_ask(self);
	else if (strcmp(key, "F5") == 0 || strcmp(key, "r") == 0)
	{
		strip_clear(self);
		ai_gui_kit_refresh(self);
	}
	else if (!showing(self, "list"))
		return FALSE;
	else if (strcmp(key, "j") == 0 || strcmp(key, "Down") == 0)
		move_by(self, 1);
	else if (strcmp(key, "k") == 0 || strcmp(key, "Up") == 0)
		move_by(self, -1);
	else if (strcmp(key, "C-d") == 0 || strcmp(key, "Page_Down") == 0)
		move_by(self, 10);
	else if (strcmp(key, "C-u") == 0 || strcmp(key, "Page_Up") == 0)
		move_by(self, -10);
	else if (strcmp(key, "g") == 0 || strcmp(key, "Home") == 0)
		move_by(self, -(gint)ai_gui_kit_get_n_rows(self));
	else if (strcmp(key, "G") == 0 || strcmp(key, "End") == 0)
		move_by(self, (gint)ai_gui_kit_get_n_rows(self));
	else if (strcmp(key, "J") == 0)
		scroll_detail(self, 0.5);
	else if (strcmp(key, "K") == 0)
		scroll_detail(self, -0.5);
	else if (strcmp(key, "/") == 0 && gtk_widget_get_visible(self->filter))
		gtk_widget_grab_focus(self->filter);
	else if ((strcmp(key, "RET") == 0 || strcmp(key, "l") == 0 || strcmp(key, "Right") == 0) && self->detail != NULL &&
	         !self->wide && ai_gui_kit_get_selected(self) != NULL)
	{
		self->detail_open = TRUE;
		ai_gui_kit_update_detail(self);
	}
	else if (self->marks && strcmp(key, "m") == 0 && ai_gui_kit_get_selected(self) != NULL)
	{
		ai_gui_kit_mark(self, ai_gui_kit_get_selected(self), !ai_gui_kit_get_selected(self)->marked);
		move_by(self, 1);
	}
	else if (self->marks && strcmp(key, "ESC") == 0 && ai_gui_kit_get_n_marked(self) > 0)
		ai_gui_kit_unmark_all(self);
	else if (strcmp(key, "ESC") == 0 && *gtk_editable_get_text(GTK_EDITABLE(self->filter)) != '\0')
		gtk_editable_set_text(GTK_EDITABLE(self->filter), "");
	else
		return FALSE;
	return TRUE;
}

void
ai_gui_kit_set_key_hook(AiGuiKit *self, AiGuiKeyFunc func)
{
	self->key_hook = func;
}

void
ai_gui_kit_add_key_help(AiGuiKit *self, const gchar *key, const gchar *what)
{
	KeyHelp *help = g_new0(KeyHelp, 1);

	help->key = g_strdup(key);
	help->what = g_strdup(what);
	g_ptr_array_add(self->key_help, help);
}

/* ---- refreshing --------------------------------------------------------------- */

void
ai_gui_kit_refresh(AiGuiKit *self)
{
	if (self->refresh != NULL && !g_cancellable_is_cancelled(self->life))
		self->refresh(self);
}

void
ai_gui_kit_set_refresh(AiGuiKit *self, AiGuiRefreshFunc func)
{
	self->refresh = func;
}

void
ai_gui_kit_set_switched(AiGuiKit *self, AiGuiRefreshFunc func)
{
	self->switched = func;
}

void
ai_gui_kit_set_resized(AiGuiKit *self, AiGuiRefreshFunc func)
{
	self->resized = func;
}

static gboolean
on_tick(gpointer user_data)
{
	ai_gui_kit_refresh(user_data);
	return G_SOURCE_CONTINUE;
}

static void
tick_sync(AiGuiKit *self)
{
	drop_source(&self->tick);
	if (self->interval == 0 || !gtk_widget_get_mapped(GTK_WIDGET(self)))
		return;
	self->tick = g_timeout_source_new_seconds(self->interval);
	g_source_set_callback(self->tick, on_tick, self, NULL);
	g_source_attach(self->tick, g_main_context_get_thread_default());
}

void
ai_gui_kit_set_interval(AiGuiKit *self, guint seconds)
{
	if (self->interval == seconds)
		return;
	self->interval = seconds;
	tick_sync(self);
}

/* What the panel is about: the conversation once it is open.  A row that
 * was never looked at has no provider and nothing to show yet. */
static void
session_apply(AiGuiKit *self)
{
	AiGuiSession *session = self->given != NULL && ai_gui_session_get_open(self->given) ? self->given : NULL;

	g_set_object(&self->session, session);
	if (self->question != NULL)
		question_end(self, NULL);   /* it was about the other one */
	help_end(self);
	strip_clear(self);
	rows_clear(self);
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "page");
	if (self->switched != NULL)
		self->switched(self);
	ai_gui_kit_update_acts(self);
	ai_gui_kit_refresh(self);
}

static void
on_session_open(AiGuiSession *session, GParamSpec *pspec, gpointer user_data)
{
	AiGuiKit *self = user_data;

	if ((self->session != NULL) != ai_gui_session_get_open(session))
		session_apply(self);
}

void
ai_gui_kit_set_session(GtkWidget *panel, AiGuiSession *session)
{
	AiGuiKit *self = AI_GUI_KIT(panel);

	if (self->given == session)
		return;
	if (self->given != NULL)
		g_signal_handlers_disconnect_by_data(self->given, self);
	g_set_object(&self->given, session);
	if (session != NULL)
		g_signal_connect(session, "notify::open", G_CALLBACK(on_session_open), self);
	session_apply(self);
}

void
ai_gui_kit_set_go(AiGuiKit *self, const gchar *id, AiGuiGoFunc go)
{
	g_autofree gchar *key = g_strconcat("aip-panel-", id, NULL);
	GWeakRef *ref;

	self->go = go;
	if (self->window == NULL)
		return;
	ref = g_object_get_data(G_OBJECT(self->window), key);
	if (ref == NULL)
	{
		ref = g_new0(GWeakRef, 1);
		g_weak_ref_init(ref, NULL);
		g_object_set_data_full(G_OBJECT(self->window), key, ref, weak_free);
	}
	g_weak_ref_set(ref, self);
}

gboolean
ai_gui_panel_go(AiGuiWindow *window, const gchar *id, const gchar *argument)
{
	g_autofree gchar *key = g_strconcat("aip-panel-", id, NULL);
	GWeakRef *ref = g_object_get_data(G_OBJECT(window), key);
	g_autoptr(AiGuiKit) self = ref != NULL ? g_weak_ref_get(ref) : NULL;

	if (self == NULL || self->go == NULL || g_cancellable_is_cancelled(self->life))
		return FALSE;
	self->go(self, argument);
	return TRUE;
}

/* ---- a place to write ------------------------------------------------------------ */

typedef struct
{
	AiGuiKit         *kit;      /* the pill is inside it */
	GtkTextBuffer    *buffer;
	GtkWidget        *view;
	GtkWidget        *hint;
	GtkWidget        *button;
	AiGuiAskFunc      func;
	AiGuiRefreshFunc  leave;
} Pill;

static void
pill_send(Pill *pill)
{
	GtkTextIter start, end;
	g_autofree gchar *text = NULL;
	g_autoptr(AiGuiKit) kit = g_object_ref(pill->kit);

	gtk_text_buffer_get_bounds(pill->buffer, &start, &end);
	text = gtk_text_buffer_get_text(pill->buffer, &start, &end, FALSE);
	g_strstrip(text);
	if (*text == '\0')
		return;
	gtk_text_buffer_set_text(pill->buffer, "", -1);
	pill->func(kit, text, NULL);
}

static void
on_pill_send(GtkButton *button, gpointer user_data)
{
	pill_send(user_data);
}

static void
on_pill_changed(GtkTextBuffer *buffer, gpointer user_data)
{
	Pill *pill = user_data;
	gboolean empty = gtk_text_buffer_get_char_count(buffer) == 0;

	gtk_widget_set_visible(pill->hint, empty);
	gtk_widget_set_sensitive(pill->button, !empty);
}

static gboolean
on_pill_key(GtkEventControllerKey *controller, guint keyval, guint code, GdkModifierType state, gpointer user_data)
{
	Pill *pill = user_data;

	if (gtk_text_view_im_context_filter_keypress(GTK_TEXT_VIEW(pill->view),
	    gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(controller))))
		return TRUE;
	if (keyval == GDK_KEY_Escape)
	{
		if (pill->leave != NULL)
			pill->leave(pill->kit);
		else
			gtk_widget_grab_focus(GTK_WIDGET(pill->kit));
		return TRUE;
	}
	if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && (state & GDK_SHIFT_MASK) == 0)
	{
		pill_send(pill);
		return TRUE;
	}
	return FALSE;
}

GtkWidget *
ai_gui_kit_pill_new(AiGuiKit *self, const gchar *hint, const gchar *verb, AiGuiAskFunc func, AiGuiRefreshFunc leave)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *scroll = gtk_scrolled_window_new();
	GtkEventController *keys = gtk_event_controller_key_new();
	Pill *pill = g_new0(Pill, 1);

	pill->kit = self;
	pill->func = func;
	pill->leave = leave;
	pill->view = gtk_text_view_new();
	pill->buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(pill->view));
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(pill->view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(pill->view), 7);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(pill->view), 7);
	gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(pill->view), FALSE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(pill->view), GTK_ACCESSIBLE_PROPERTY_LABEL, hint, -1);
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_pill_key), pill);
	gtk_widget_add_controller(pill->view, keys);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 140);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), pill->view);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), scroll);
	pill->hint = row_label("dim-label");
	gtk_label_set_text(GTK_LABEL(pill->hint), hint);
	gtk_widget_set_can_target(pill->hint, FALSE);
	gtk_widget_set_margin_top(pill->hint, 7);
	gtk_widget_set_halign(pill->hint, GTK_ALIGN_FILL);
	gtk_widget_set_valign(pill->hint, GTK_ALIGN_START);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), pill->hint);
	gtk_widget_set_hexpand(overlay, TRUE);
	gtk_box_append(GTK_BOX(box), overlay);
	pill->button = gtk_button_new_from_icon_name("go-up-symbolic");
	gtk_widget_add_css_class(pill->button, "circular");
	gtk_widget_add_css_class(pill->button, "suggested-action");
	gtk_widget_set_valign(pill->button, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(pill->button, 2);
	gtk_widget_set_tooltip_text(pill->button, verb);
	gtk_widget_set_sensitive(pill->button, FALSE);
	g_signal_connect(pill->button, "clicked", G_CALLBACK(on_pill_send), pill);
	gtk_box_append(GTK_BOX(box), pill->button);
	g_signal_connect(pill->buffer, "changed", G_CALLBACK(on_pill_changed), pill);
	gtk_widget_add_css_class(box, "aip-pill");
	g_object_set_data_full(G_OBJECT(box), "pill", pill, g_free);
	return box;
}

void
ai_gui_pill_set_text(GtkWidget *widget, const gchar *text)
{
	Pill *pill = g_object_get_data(G_OBJECT(widget), "pill");

	gtk_text_buffer_set_text(pill->buffer, text, -1);
}

void
ai_gui_pill_focus(GtkWidget *widget)
{
	gtk_widget_grab_focus(((Pill *)g_object_get_data(G_OBJECT(widget), "pill"))->view);
}

/* ---- lists and colours outside the kit's own list --------------------------------- */

GtkWidget *
ai_gui_row_list_new(GtkSelectionModel *model)
{
	GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
	GtkWidget *list;

	g_signal_connect(factory, "setup", G_CALLBACK(on_row_setup), NULL);
	g_signal_connect(factory, "bind", G_CALLBACK(on_row_bind), NULL);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_row_unbind), NULL);
	list = gtk_list_view_new(model, factory);
	gtk_widget_add_css_class(list, "aip-panel-list");
	return list;
}

/* libadwaita's own pages where the theme has none of its own. */
void
ai_gui_page_colour(GdkRGBA *out)
{
	const AiTheme *theme = ai_theme_find(ai_gui_style_get_theme(), NULL);
	guint rgb;

	if (theme != NULL && !ai_theme_is_native(theme))
		rgb = theme->background;
	else
		rgb = adw_style_manager_get_dark(adw_style_manager_get_default()) ? 0x222226 : 0xfafafb;
	out->red = (gfloat)((rgb >> 16) & 255) / 255.0f;
	out->green = (gfloat)((rgb >> 8) & 255) / 255.0f;
	out->blue = (gfloat)(rgb & 255) / 255.0f;
	out->alpha = 1.0f;
}

void
ai_gui_accent_colour(GdkRGBA *out)
{
	const AiTheme *theme = ai_theme_find(ai_gui_style_get_theme(), NULL);

	if (theme != NULL && !ai_theme_is_native(theme))
	{
		out->red = (gfloat)((theme->accent >> 16) & 255) / 255.0f;
		out->green = (gfloat)((theme->accent >> 8) & 255) / 255.0f;
		out->blue = (gfloat)(theme->accent & 255) / 255.0f;
		out->alpha = 1.0f;
	}
	else
	{
		AdwStyleManager *manager = adw_style_manager_get_default();

		adw_accent_color_to_standalone_rgba(adw_style_manager_get_accent_color(manager),
		                                    adw_style_manager_get_dark(manager), out);
	}
}

/* libadwaita's accents can lie outside sRGB: a channel above one. */
static guint
byte_of(gfloat part)
{
	return (guint)(CLAMP(part, 0.0f, 1.0f) * 255.0f + 0.5f);
}

guint
ai_gui_rgb(const GdkRGBA *colour)
{
	return (byte_of(colour->red) << 16) | (byte_of(colour->green) << 8) | byte_of(colour->blue);
}

/* ---- the widget ---------------------------------------------------------------- */

static gboolean
on_relayout(gpointer user_data)
{
	AiGuiKit *self = user_data;

	g_clear_pointer(&self->relayout, g_source_unref);
	if (self->wide)
	{
		self->detail_open = FALSE;
		gtk_paned_set_position(GTK_PANED(self->paned), gtk_widget_get_width(GTK_WIDGET(self)) * 2 / 5);
	}
	ai_gui_kit_update_detail(self);
	if (self->resized != NULL)
		self->resized(self);
	return G_SOURCE_REMOVE;
}

static void
ai_gui_kit_size_allocate(GtkWidget *widget, gint width, gint height, gint baseline)
{
	AiGuiKit *self = AI_GUI_KIT(widget);
	gboolean wide = width >= WIDE_FROM;

	gtk_widget_allocate(self->root, width, height, baseline, NULL);
	if (wide != self->wide)
	{
		self->wide = wide;
		later(&self->relayout, on_relayout, self);
	}
}

static void
ai_gui_kit_measure(GtkWidget *widget, GtkOrientation orientation, gint for_size, gint *minimum, gint *natural,
                   gint *minimum_baseline, gint *natural_baseline)
{
	gtk_widget_measure(AI_GUI_KIT(widget)->root, orientation, for_size, minimum, natural, minimum_baseline,
	                   natural_baseline);
}

static void
ai_gui_kit_map(GtkWidget *widget)
{
	AiGuiKit *self = AI_GUI_KIT(widget);

	GTK_WIDGET_CLASS(ai_gui_kit_parent_class)->map(widget);
	tick_sync(self);
	/* It was behind another tab: what it shows may be old. */
	if (self->was_hidden)
		ai_gui_kit_refresh(self);
	self->was_hidden = FALSE;
}

static void
ai_gui_kit_unmap(GtkWidget *widget)
{
	GTK_WIDGET_CLASS(ai_gui_kit_parent_class)->unmap(widget);
	drop_source(&AI_GUI_KIT(widget)->tick);
	AI_GUI_KIT(widget)->was_hidden = TRUE;
}

static gboolean
ai_gui_kit_grab_focus(GtkWidget *widget)
{
	AiGuiKit *self = AI_GUI_KIT(widget);

	if (showing(self, "list") && ai_gui_kit_get_n_rows(self) > 0)
	{
		focus_list(self);
		return TRUE;
	}
	if (showing(self, "content") && gtk_widget_child_focus(self->content, GTK_DIR_TAB_FORWARD))
		return TRUE;
	gtk_widget_set_focusable(self->root, TRUE);
	return gtk_widget_grab_focus(self->root);
}

static void
ai_gui_kit_dispose(GObject *object)
{
	AiGuiKit *self = AI_GUI_KIT(object);
	guint i;

	g_cancellable_cancel(self->life);
	if (self->question != NULL)
		question_end(self, NULL);
	/* A look is pointless now; a change is not stopped half way. */
	for (i = 0; i < G_N_ELEMENTS(self->loads); i++)
	{
		if (self->loads[i] != NULL)
			g_cancellable_cancel(self->loads[i]);
		g_clear_object(&self->loads[i]);
	}
	g_clear_object(&self->acting);
	drop_source(&self->tick);
	drop_source(&self->relayout);
	drop_source(&self->redetail);
	if (self->selection != NULL)
		g_signal_handlers_disconnect_by_data(self->selection, self);
	self->detail = NULL;
	self->refresh = NULL;
	g_clear_pointer(&self->root, gtk_widget_unparent);
	if (self->state_free != NULL && self->state != NULL)
		self->state_free(self->state);
	self->state = NULL;
	if (self->given != NULL)
		g_signal_handlers_disconnect_by_data(self->given, self);
	g_clear_object(&self->given);
	g_clear_object(&self->session);
	g_clear_weak_pointer(&self->window);
	G_OBJECT_CLASS(ai_gui_kit_parent_class)->dispose(object);
}

static void
ai_gui_kit_finalize(GObject *object)
{
	AiGuiKit *self = AI_GUI_KIT(object);

	g_clear_object(&self->life);
	g_clear_object(&self->selection);
	g_clear_object(&self->shown);
	g_ptr_array_unref(self->rows);
	g_ptr_array_unref(self->key_help);
	G_OBJECT_CLASS(ai_gui_kit_parent_class)->finalize(object);
}

static void
ai_gui_kit_class_init(AiGuiKitClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	object_class->dispose = ai_gui_kit_dispose;
	object_class->finalize = ai_gui_kit_finalize;
	widget_class->size_allocate = ai_gui_kit_size_allocate;
	widget_class->measure = ai_gui_kit_measure;
	widget_class->map = ai_gui_kit_map;
	widget_class->unmap = ai_gui_kit_unmap;
	widget_class->grab_focus = ai_gui_kit_grab_focus;
	gtk_widget_class_set_css_name(widget_class, "aipanel");
	gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_GROUP);
}

static GtkWidget *
strip_new(const gchar *css, GtkWidget **label, GtkWidget **out_button, const gchar *button_label, GCallback clicked, gpointer data, gboolean spin)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *button = gtk_button_new_with_label(button_label);

	gtk_widget_add_css_class(box, css);
	if (spin)
		gtk_box_append(GTK_BOX(box), adw_spinner_new());
	*label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(*label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(*label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(*label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_lines(GTK_LABEL(*label), 4);
	gtk_label_set_ellipsize(GTK_LABEL(*label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(*label, TRUE);
	gtk_box_append(GTK_BOX(box), *label);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", clicked, data);
	gtk_box_append(GTK_BOX(box), button);
	gtk_widget_set_visible(box, FALSE);
	if (out_button != NULL)
		*out_button = button;
	return box;
}

static void
on_strip_retry(GtkButton *button, gpointer user_data)
{
	strip_clear(user_data);
	ai_gui_kit_refresh(user_data);
}

static void
on_refresh_clicked(GtkButton *button, gpointer user_data)
{
	strip_clear(user_data);
	ai_gui_kit_refresh(user_data);
}

static void
ai_gui_kit_init(AiGuiKit *self)
{
	GtkListItemFactory *factory;
	GtkEventController *keys;
	GtkWidget *refresh;

	self->life = g_cancellable_new();
	self->rows = g_ptr_array_new_with_free_func(g_object_unref);
	self->key_help = g_ptr_array_new_with_free_func(key_help_free);
	self->shown = g_list_store_new(AI_GUI_TYPE_ROW);
	self->selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(self->shown)));
	gtk_single_selection_set_autoselect(self->selection, FALSE);
	gtk_single_selection_set_can_unselect(self->selection, TRUE);

	self->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->root, "aip-panel");
	gtk_widget_set_parent(self->root, GTK_WIDGET(self));

	self->head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	gtk_widget_add_css_class(self->head, "aip-panel-head");
	self->caption = row_label("aip-panel-caption");
	gtk_widget_set_hexpand(self->caption, TRUE);
	gtk_box_append(GTK_BOX(self->head), self->caption);
	self->spinner = adw_spinner_new();
	gtk_widget_set_visible(self->spinner, FALSE);
	gtk_box_append(GTK_BOX(self->head), self->spinner);
	self->head_acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	gtk_box_append(GTK_BOX(self->head), self->head_acts);
	refresh = gtk_button_new_from_icon_name("view-refresh-symbolic");
	gtk_widget_add_css_class(refresh, "flat");
	gtk_widget_set_tooltip_text(refresh, _("Read again (F5)"));
	g_signal_connect(refresh, "clicked", G_CALLBACK(on_refresh_clicked), self);
	gtk_box_append(GTK_BOX(self->head), refresh);
	self->head_menu = menu_button_new(self, _("More"));
	gtk_widget_set_visible(self->head_menu, FALSE);
	gtk_box_append(GTK_BOX(self->head), self->head_menu);
	gtk_box_append(GTK_BOX(self->root), self->head);

	self->strip = strip_new("aip-panel-strip", &self->strip_text, &self->strip_button, _("Try again"), G_CALLBACK(on_strip_retry), self, FALSE);
	gtk_box_append(GTK_BOX(self->root), self->strip);

	self->filter = gtk_search_entry_new();
	gtk_widget_add_css_class(self->filter, "aip-panel-filter");
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(self->filter), _("Filter (/)"));
	gtk_widget_set_visible(self->filter, FALSE);
	g_signal_connect(self->filter, "search-changed", G_CALLBACK(on_filter_changed), self);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_filter_key), self);
	gtk_widget_add_controller(self->filter, keys);

	self->top = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_visible(self->top, FALSE);
	gtk_box_append(GTK_BOX(self->root), self->top);

	self->stack = gtk_stack_new();
	gtk_stack_set_hhomogeneous(GTK_STACK(self->stack), FALSE);
	gtk_stack_set_vhomogeneous(GTK_STACK(self->stack), FALSE);
	gtk_widget_set_vexpand(self->stack, TRUE);
	gtk_box_append(GTK_BOX(self->root), self->stack);

	self->page = adw_status_page_new();
	gtk_widget_add_css_class(self->page, "compact");
	gtk_stack_add_named(GTK_STACK(self->stack), self->page, "page");

	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_row_setup), NULL);
	g_signal_connect(factory, "bind", G_CALLBACK(on_row_bind), NULL);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_row_unbind), NULL);
	self->list = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(self->selection)), factory);
	gtk_widget_add_css_class(self->list, "aip-panel-list");
	g_signal_connect(self->list, "activate", G_CALLBACK(on_activate), self);
	g_signal_connect(self->selection, "notify::selected-item", G_CALLBACK(on_selected), self);
	self->list_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->list_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->list_scroll), self->list);
	self->detail_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->detail_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_visible(self->detail_scroll, FALSE);
	self->paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_widget_set_vexpand(self->list_scroll, TRUE);
	self->list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(self->list_box), self->filter);
	gtk_box_append(GTK_BOX(self->list_box), self->list_scroll);
	gtk_paned_set_start_child(GTK_PANED(self->paned), self->list_box);
	gtk_paned_set_end_child(GTK_PANED(self->paned), self->detail_scroll);
	gtk_paned_set_resize_start_child(GTK_PANED(self->paned), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(self->paned), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(self->paned), FALSE);
	gtk_stack_add_named(GTK_STACK(self->stack), self->paned, "list");

	self->sheet = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_add_css_class(self->sheet, "aip-sheet");
	gtk_stack_add_named(GTK_STACK(self->stack), self->sheet, "sheet");
	self->help = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->help), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_stack_add_named(GTK_STACK(self->stack), self->help, "help");

	self->bottom = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_visible(self->bottom, FALSE);
	gtk_box_append(GTK_BOX(self->root), self->bottom);
	self->doing = strip_new("aip-panel-doing", &self->doing_text, NULL, _("Stop"), G_CALLBACK(on_stop_acting), self, TRUE);
	gtk_box_append(GTK_BOX(self->root), self->doing);
	self->bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_add_css_class(self->bar, "aip-panel-bar");
	gtk_widget_set_visible(self->bar, FALSE);
	gtk_box_append(GTK_BOX(self->root), self->bar);
}

GtkWidget *
ai_gui_kit_new(AiGuiWindow *window, const AiGuiAct *acts, gpointer state, GDestroyNotify state_free)
{
	AiGuiKit *self = g_object_new(AI_GUI_TYPE_KIT, NULL);

	g_set_weak_pointer(&self->window, window);
	self->acts = acts;
	self->state = state;
	self->state_free = state_free;
	gtk_widget_set_hexpand(GTK_WIDGET(self), TRUE);
	gtk_widget_set_vexpand(GTK_WIDGET(self), TRUE);
	return GTK_WIDGET(self);
}

/* ================================================================
 * Cards
 * ================================================================ */

GtkWidget *
ai_gui_badge_new(const gchar *text, AiGuiTone tone)
{
	GtkWidget *label = gtk_label_new(text);

	gtk_widget_add_css_class(label, "aip-badge");
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 18);
	gtk_label_set_single_line_mode(GTK_LABEL(label), TRUE);
	gtk_widget_set_valign(label, GTK_ALIGN_CENTER);
	set_tone(label, tone);
	return label;
}

GtkWidget *
ai_gui_card_page(void)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);

	gtk_widget_set_margin_top(page, 10);
	gtk_widget_set_margin_bottom(page, 16);
	gtk_widget_set_margin_start(page, 12);
	gtk_widget_set_margin_end(page, 12);
	gtk_widget_set_valign(page, GTK_ALIGN_START);
	return page;
}

GtkWidget *
ai_gui_card_heading(const gchar *title)
{
	GtkWidget *label = row_label("aip-card-title");

	gtk_label_set_text(GTK_LABEL(label), title);
	return label;
}

GtkWidget *
ai_gui_card_new(GtkWidget *page, const gchar *title)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	if (title != NULL)
		gtk_box_append(GTK_BOX(page), ai_gui_card_heading(title));
	gtk_widget_add_css_class(card, "card");
	gtk_widget_add_css_class(card, "aip-card");
	gtk_box_append(GTK_BOX(page), card);
	return card;
}

void
ai_gui_card_append(GtkWidget *card, GtkWidget *child)
{
	gtk_box_append(GTK_BOX(card), child);
}

void
ai_gui_card_fact(GtkWidget *card, const gchar *label, const gchar *value, AiGuiTone tone)
{
	GtkWidget *row, *left, *right;
	g_autofree gchar *text = NULL;

	if (value == NULL || *value == '\0')
		return;
	text = ai_gui_plain_line(value);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(row, "aip-card-row");
	left = gtk_label_new(label);
	gtk_label_set_xalign(GTK_LABEL(left), 0.0f);
	gtk_widget_set_valign(left, GTK_ALIGN_START);
	gtk_widget_add_css_class(left, "aip-card-label");
	right = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(right), 1.0f);
	gtk_label_set_wrap(GTK_LABEL(right), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(right), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_justify(GTK_LABEL(right), GTK_JUSTIFY_RIGHT);
	gtk_label_set_selectable(GTK_LABEL(right), TRUE);
	gtk_widget_set_hexpand(right, TRUE);
	gtk_widget_set_can_focus(right, FALSE);
	if (tone != AI_GUI_TONE_NONE)
		set_tone(right, tone);
	gtk_box_append(GTK_BOX(row), left);
	gtk_box_append(GTK_BOX(row), right);
	gtk_box_append(GTK_BOX(card), row);
}

GtkWidget *
ai_gui_card_text(GtkWidget *card, const gchar *text, gboolean mono, gboolean dim)
{
	g_autofree gchar *shown = ai_gui_plain_text(text);
	GtkWidget *label = gtk_label_new(shown);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_widget_set_can_focus(label, FALSE);
	gtk_widget_add_css_class(label, "aip-card-text");
	if (mono)
		gtk_widget_add_css_class(label, "monospace");
	if (dim)
		gtk_widget_add_css_class(label, "dim-label");
	gtk_box_append(GTK_BOX(card), label);
	return label;
}

/* "  Label   value" lines, as the library aligns them for a terminal. */
void
ai_gui_card_details(GtkWidget *card, const gchar *details)
{
	g_auto(GStrv) lines = g_strsplit(details != NULL ? details : "", "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		gchar *line = g_strstrip(lines[i]), *gap = strstr(line, "  ");

		if (*line == '\0' || i == 0)
			continue;   /* the first one names it, as the heading does */
		if (gap == NULL)
		{
			ai_gui_card_text(card, line, FALSE, TRUE);
			continue;
		}
		*gap = '\0';
		if (g_str_has_suffix(line, ":"))
			line[strlen(line) - 1] = '\0';
		ai_gui_card_fact(card, line, g_strstrip(gap + 1), AI_GUI_TONE_NONE);
	}
}

GtkWidget *
ai_gui_card_button(GtkWidget *card, const gchar *label, const gchar *icon, GCallback clicked, gpointer data)
{
	GtkWidget *button = gtk_button_new();
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *text = row_label("aip-row-title");

	gtk_label_set_text(GTK_LABEL(text), label);
	if (icon != NULL)
		gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name(icon));
	gtk_box_append(GTK_BOX(line), text);
	gtk_button_set_child(GTK_BUTTON(button), line);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "aip-card-button");
	g_signal_connect(button, "clicked", clicked, data);
	gtk_box_append(GTK_BOX(card), button);
	return button;
}

GtkWidget *
ai_gui_card_markdown(GtkWidget *card, const gchar *markdown)
{
	g_autofree gchar *text = ai_gui_plain_text(markdown);
	g_autoptr(AiViewBlock) block = AI_VIEW_BLOCK(ai_view_text_block_new());
	g_autoptr(AiRenderedText) rendered = NULL;
	g_autoptr(PangoAttrList) attributes = NULL;
	GtkWidget *label;

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), text);
	ai_view_block_set_complete(block, TRUE);
	rendered = ai_view_block_render(block, 0);
	label = ai_gui_card_text(card, ai_rendered_text_get_text(rendered), FALSE, FALSE);
	attributes = ai_gui_style_attributes(rendered);
	/* The offsets hold only for the very text they were made for. */
	if (strcmp(gtk_label_get_text(GTK_LABEL(label)), ai_rendered_text_get_text(rendered)) == 0)
		gtk_label_set_attributes(GTK_LABEL(label), attributes);
	return label;
}

/* ================================================================
 * What most panels ask about the conversation
 * ================================================================ */

const gchar *
ai_gui_kit_directory(AiGuiKit *self)
{
	return self->session != NULL ? ai_gui_session_get_working_directory(self->session) : NULL;
}

const gchar *
ai_gui_kit_session_id(AiGuiKit *self)
{
	AiWorkSession *work;

	if (self->session == NULL)
		return NULL;
	work = ai_gui_session_get_work(self->session);
	return work != NULL ? ai_work_session_get_id(work) : ai_gui_session_get_id(self->session);
}

gboolean
ai_gui_kit_need_session(AiGuiKit *self)
{
	if (self->session != NULL)
		return TRUE;
	ai_gui_kit_set_caption(self, "");
	if (self->given != NULL)
	{
		ai_gui_kit_show_loading(self, _("Opening the conversation\xe2\x80\xa6"));
		return FALSE;
	}
	ai_gui_kit_show_empty(self, "chat-message-new-symbolic", _("No conversation"),
	                      _("Open or start a conversation; this panel shows what belongs to it."));
	return FALSE;
}

gchar *
ai_gui_kit_dup_time(gint64 time_us)
{
	return time_us > 0 ? ai_gui_format_relative_time(time_us / G_USEC_PER_SEC) : NULL;
}

gchar *
ai_gui_kit_dup_iso_time(const gchar *text)
{
	g_autoptr(GTimeZone) utc = g_time_zone_new_utc();
	g_autoptr(GDateTime) at = text != NULL ? g_date_time_new_from_iso8601(text, utc) : NULL;

	return at != NULL ? ai_gui_format_relative_time(g_date_time_to_unix(at)) : g_strdup(text != NULL ? text : "");
}

void
ai_gui_kit_copy(AiGuiKit *self, const gchar *text)
{
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), text);
	ai_gui_kit_say(self, _("Copied: %s"), text);
}

/* Only addresses a browser is for, and only after a click. */
void
ai_gui_kit_open_uri(AiGuiKit *self, const gchar *uri)
{
	g_autofree gchar *scheme = uri != NULL ? g_uri_parse_scheme(uri) : NULL;
	g_autoptr(GtkUriLauncher) launcher = NULL;
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));

	if (g_strcmp0(scheme, "http") != 0 && g_strcmp0(scheme, "https") != 0)
	{
		ai_gui_kit_say(self, _("Not opened, since it is no web address: %s"), uri != NULL ? uri : "");
		return;
	}
	launcher = gtk_uri_launcher_new(uri);
	gtk_uri_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL, NULL);
}

AiDevServers *
ai_gui_kit_dev_servers(AiGuiKit *self)
{
	AiDevServers *servers;

	if (self->session == NULL || ai_gui_kit_session_id(self) == NULL)
		return NULL;
	servers = g_object_get_data(G_OBJECT(self->session), "ai-dev-servers");
	if (servers == NULL)
	{
		servers = ai_dev_servers_new(ai_gui_kit_session_id(self));
		g_object_set_data_full(G_OBJECT(self->session), "ai-dev-servers", servers, g_object_unref);
	}
	return servers;
}
