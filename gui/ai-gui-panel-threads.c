/*
 * ai-gui-panel-threads.c - Conversations without a window
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: a thread's id.  They were started by a schedule or by
 * `ai thread`; here they are read, answered and stopped.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	gchar    *soon;
	gboolean  settled;    /* show those too */
} State;

typedef struct
{
	AiThreadPost  kind;
	gchar        *id;
	gchar        *text;
	gboolean      remove;
	gboolean      settle;
} Order;

static void
state_free(gpointer data)
{
	g_free(((State *)data)->soon);
	g_free(data);
}

static void
order_free(gpointer data)
{
	g_free(((Order *)data)->id);
	g_free(((Order *)data)->text);
	g_free(data);
}

static Order *
order_new(AiThreadPost kind, const gchar *id, const gchar *text)
{
	Order *order = g_new0(Order, 1);

	order->kind = kind;
	order->id = g_strdup(id);
	order->text = g_strdup(text);
	return order;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(GError) problem = NULL;
	GPtrArray *all = g_ptr_array_new_with_free_func(g_object_unref);
	GList *list = ai_thread_record_list(NULL, &problem), *l;

	for (l = list; l != NULL; l = l->next)
	{
		/* Corrected for a process that died. */
		AiThreadRecord *now = ai_thread_peek(NULL, ai_thread_record_get_id(l->data), g_get_real_time(), NULL);

		g_ptr_array_add(all, now != NULL ? now : g_object_ref(l->data));
	}
	g_list_free_full(list, g_object_unref);
	if (problem == NULL)
		return all;
	g_ptr_array_unref(all);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static gpointer
do_order(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;

	if (order->remove)
	{
		g_autofree gchar *notice = NULL;

		return ai_thread_remove(NULL, order->id, &notice, error) ? g_strdup(notice != NULL ? notice : _("Deleted")) : NULL;
	}
	if (order->settle)
		return ai_thread_configure(NULL, order->id, "settled", order->text, g_get_real_time(), error) ? g_strdup("") : NULL;
	if (!ai_thread_post(NULL, order->id, order->kind, order->text, g_get_real_time(), error) ||
	    !ai_thread_launch(NULL, order->id, NULL, error))
		return NULL;
	return g_strdup(order->kind == AI_THREAD_POST_STOP ? _("It is told to stop") : _("Sent"));
}

static void
on_ordered(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else if (*(const gchar *)result != '\0')
		ai_gui_kit_say(kit, "%s", (const gchar *)result);
	ai_gui_kit_refresh(kit);
}

static void
give(AiGuiKit *kit, const gchar *doing, Order *order)
{
	ai_gui_kit_act(kit, doing, do_order, order, order_free, on_ordered, g_free);
}

static AiGuiTone
tone_of(AiThreadState state)
{
	switch (state)
	{
		case AI_THREAD_STATE_WORKING: return AI_GUI_TONE_WORK;
		case AI_THREAD_STATE_WAITING: return AI_GUI_TONE_WARN;
		case AI_THREAD_STATE_DONE: return AI_GUI_TONE_OK;
		case AI_THREAD_STATE_FAILED: return AI_GUI_TONE_BAD;
		case AI_THREAD_STATE_QUEUED:
		case AI_THREAD_STATE_STOPPED:
		default: return AI_GUI_TONE_DIM;
	}
}

/* What waits for an answer first, then what moved last. */
static gint
by_need(gconstpointer a, gconstpointer b)
{
	AiThreadRecord *x = *(AiThreadRecord *const *)a, *y = *(AiThreadRecord *const *)b;
	gboolean wx = ai_thread_record_get_state(x) == AI_THREAD_STATE_WAITING, wy = ai_thread_record_get_state(y) == AI_THREAD_STATE_WAITING;
	gint64 ux = 0, uy = 0;

	if (wx != wy)
		return wx ? -1 : 1;
	g_object_get(x, "updated-us", &ux, NULL);
	g_object_get(y, "updated-us", &uy, NULL);
	return ux == uy ? 0 : ux > uy ? -1 : 1;
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	GPtrArray *all = result, *rows;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *soon = NULL;
	guint i, waiting = 0, hidden = 0;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_ptr_array_sort(all, by_need);
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < all->len; i++)
	{
		AiThreadRecord *record = g_ptr_array_index(all, i);
		AiThreadState state = ai_thread_record_get_state(record);
		g_autofree gchar *title = NULL;
		g_autofree gchar *waits = NULL;
		g_autofree gchar *provider = NULL;
		g_autofree gchar *directory = NULL;
		g_autofree gchar *about = NULL;
		g_autofree gchar *folder = NULL;
		gboolean settled = FALSE;
		gint64 updated = 0;
		AiGuiRow *row;

		g_object_get(record, "title", &title, "waiting-text", &waits, "provider", &provider, "directory", &directory, "settled", &settled,
		             "updated-us", &updated, NULL);
		if (settled && !self->settled)
		{
			hidden++;
			continue;
		}
		waiting += state == AI_THREAD_STATE_WAITING;
		folder = directory != NULL ? g_path_get_basename(directory) : g_strdup("?");
		about = state == AI_THREAD_STATE_WAITING && waits != NULL ? g_strdup(waits) : g_strdup_printf("%s \xc2\xb7 %s", folder, provider != NULL ? provider : _("default provider"));
		row = ai_gui_row_new(ai_thread_record_get_id(record), title != NULL && *title != '\0' ? title : ai_thread_record_get_id(record), about);
		row->icon = "chat-message-new-symbolic";
		row->tone = tone_of(state);
		row->meta = ai_gui_kit_dup_time(updated);
		row->dim = settled;
		ai_gui_row_set_badge(row, state == AI_THREAD_STATE_WAITING ? _("needs you") : ai_thread_state_to_string(state), tone_of(state));
		ai_gui_row_set_data(row, g_object_ref(record), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	if (rows->len == 0)
	{
		g_ptr_array_unref(rows);
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "chat-message-new-symbolic", hidden > 0 ? _("Every thread is settled") : _("No threads"),
		                      hidden > 0 ? _("s shows them.") : _("A schedule starts one for each run, and so does `ai thread start` in a shell. They go on without a window."));
		return;
	}
	caption = waiting > 0 ? g_strdup_printf(ngettext_gui("%u needs you", "%u need you", waiting), waiting)
		: g_strdup_printf(ngettext_gui("%u thread", "%u threads", rows->len), rows->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_update_detail(kit);
	soon = g_steal_pointer(&self->soon);
	if (soon != NULL && !ai_gui_kit_select(kit, soon))
		ai_gui_kit_say(kit, _("This thread is settled or gone"));
}

static void
on_refresh(AiGuiKit *kit)
{
	ai_gui_kit_show_loading(kit, _("Reading the threads\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_list, NULL, NULL, on_listed, (GDestroyNotify)g_ptr_array_unref);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	AiThreadRecord *record = row->data;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *details = ai_thread_record_dup_details(record);
	g_autofree gchar *waits = NULL;
	g_autofree gchar *tool = NULL;
	g_autofree gchar *input = NULL;
	guint n = ai_thread_record_get_n_messages(record), i;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_details(card, details);
	g_object_get(record, "waiting-text", &waits, "waiting-tool", &tool, "waiting-input", &input, NULL);
	if (ai_thread_record_get_state(record) == AI_THREAD_STATE_WAITING)
	{
		card = ai_gui_card_new(page, _("It waits for your answer"));
		ai_gui_card_text(card, waits != NULL ? waits : "", FALSE, FALSE);
		ai_gui_card_fact(card, _("Tool"), tool, AI_GUI_TONE_WARN);
		if (input != NULL && *input != '\0')
			ai_gui_card_text(card, input, TRUE, FALSE);
	}
	for (i = n > 40 ? n - 40 : 0; i < n; i++)
	{
		const gchar *role, *text;
		gint64 at;
		g_autofree gchar *when = NULL;

		if (!ai_thread_record_get_message(record, i, &role, &text, &at))
			continue;
		when = ai_gui_kit_dup_time(at);
		card = ai_gui_card_new(page, NULL);
		ai_gui_card_fact(card, g_strcmp0(role, "user") == 0 ? _("Asked") : _("Answered"), when != NULL ? when : "?", AI_GUI_TONE_DIM);
		ai_gui_card_markdown(card, text);
	}
	return page;
}

/* ---- answering ---------------------------------------------------------------------------- */

static void
on_answer(AiGuiKit *kit, const gchar *value, gpointer data)
{
	if (*value != '\0')
		give(kit, _("Answering"), order_new(AI_THREAD_POST_ANSWER, data, value));
}

static void
act_answer(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *kind = NULL;
	g_autofree gchar *waits = NULL;
	g_autofree gchar *input = NULL;
	g_autofree gchar *note = NULL;
	GList *candidates = NULL;

	g_object_get(row->data, "waiting-kind", &kind, "waiting-text", &waits, "waiting-input", &input, NULL);
	if (g_strcmp0(kind, "approval") == 0)
	{
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Do not allow it"), NULL, "deny"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Allow it once"), NULL, "allow"));
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_PROMPT_ACTION, _("Allow this tool in this thread from now on"), NULL, "always"));
	}
	note = g_strdup_printf("%s %s", waits != NULL ? waits : "", input != NULL ? input : "");
	ai_gui_kit_ask(kit, "panel-thread-answer", _("Answer"), NULL, candidates, candidates != NULL, note, on_answer, g_strdup(row->id), g_free);
}

static gchar *
why_answer(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_thread_record_get_state(row->data) == AI_THREAD_STATE_WAITING ? NULL : g_strdup("");
}

static gboolean
is_working(AiGuiRow *row)
{
	return row != NULL && (ai_thread_record_get_state(row->data) == AI_THREAD_STATE_WORKING || ai_thread_record_get_state(row->data) == AI_THREAD_STATE_QUEUED);
}

static void
on_message(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = data;

	if (*value != '\0')
		give(kit, _("Sending"), order_new(order->kind, order->id, value));
}

static void
act_send(AiGuiKit *kit, AiGuiRow *row)
{
	gboolean working = is_working(row);

	ai_gui_kit_write(kit, _("Say to this thread"), working ? _("It is working: this is put into the turn, or comes next.")
	                 : _("This starts a turn, which is paid for or counted as any other."), NULL, _("Send"), on_message,
	                 order_new(working ? AI_THREAD_POST_STEER : AI_THREAD_POST_SEND, row->id, NULL), order_free);
}

static void
on_stop(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	give(kit, _("Stopping"), order_new(AI_THREAD_POST_STOP, data, NULL));
}

static void
act_stop(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *details = ai_thread_record_dup_details(row->data);

	ai_gui_kit_confirm(kit, _("Stop this thread?"), details, _("Stop it"), TRUE, on_stop, g_strdup(row->id), g_free);
}

static gchar *
why_working(AiGuiKit *kit, AiGuiRow *row)
{
	return is_working(row) || (row != NULL && ai_thread_record_get_state(row->data) == AI_THREAD_STATE_WAITING) ? NULL : g_strdup("");
}

static void
on_remove(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Order *order = order_new(AI_THREAD_POST_STOP, data, NULL);

	order->remove = TRUE;
	give(kit, _("Deleting"), order);
}

static void
act_remove(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *details = ai_thread_record_dup_details(row->data);
	g_autofree gchar *text = g_strdup_printf(_("%s\n\nWhat was said is deleted for good. A worktree that was made for it goes only when there is no work in it."), details);

	ai_gui_kit_confirm(kit, _("Delete this thread?"), text, _("Delete it"), TRUE, on_remove, g_strdup(row->id), g_free);
}

static gchar *
why_idle(AiGuiKit *kit, AiGuiRow *row)
{
	return is_working(row) ? g_strdup(_("stop it first")) : NULL;
}

static void
act_settle(AiGuiKit *kit, AiGuiRow *row)
{
	gboolean settled = FALSE;
	Order *order;

	g_object_get(row->data, "settled", &settled, NULL);
	order = order_new(AI_THREAD_POST_CONFIGURE, row->id, settled ? "false" : "true");
	order->settle = TRUE;
	give(kit, settled ? _("Bringing it back") : _("Settling"), order);
}

static void
act_show(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);

	self->settled = !self->settled;
	ai_gui_kit_refresh(kit);
}

static void
act_schedules(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "schedules", NULL);
}

static const AiGuiAct ACTS[] = {
	{ "a", N_("Answer"), NULL, AI_GUI_ACT_PRIMARY, act_answer, why_answer },
	{ "m", N_("Say something"), NULL, AI_GUI_ACT_PRIMARY, act_send, NULL },
	{ "x", N_("Stop"), NULL, AI_GUI_ACT_PRIMARY | AI_GUI_ACT_DANGER, act_stop, why_working },
	{ "e", N_("Settle, or bring back"), NULL, 0, act_settle, NULL },
	{ "D", N_("Delete"), NULL, AI_GUI_ACT_DANGER, act_remove, why_idle },
	{ "s", N_("Show settled ones"), NULL, AI_GUI_ACT_PANEL, act_show, NULL },
	{ "t", N_("Schedules"), "alarm-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_schedules, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	State *self = ai_gui_kit_state(kit);

	g_free(self->soon);
	self->soon = g_strdup(argument);
	self->settled = TRUE;
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
threads_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->soon = g_strdup(argument);
	self->settled = argument != NULL;
	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "threads", on_go);
	ai_gui_kit_set_interval(kit, 5);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_threads = {
	"threads", N_("Threads"), "chat-message-new-symbolic", NULL, FALSE,
	threads_create, ai_gui_kit_set_session, ai_gui_kit_key
};
