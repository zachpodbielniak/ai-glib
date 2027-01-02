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
	AiInteraction *asked;      /* answered here; for AI_THREAD_POST_ANSWER */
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
	g_clear_object(&((Order *)data)->asked);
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

		if (now == NULL)
			now = g_object_ref(l->data);
		/* "ai-gui", when a window has it open: it is that window's turn. */
		g_object_set_data_full(G_OBJECT(now), "holder", ai_thread_dup_holder(NULL, ai_thread_record_get_id(now)), g_free);
		g_ptr_array_add(all, now);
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
	if (order->asked != NULL)
		return ai_thread_answer(NULL, order->id, order->asked, g_get_real_time(), error) && ai_thread_launch(NULL, order->id, NULL, error)
			? g_strdup(_("Answered")) : NULL;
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
		gboolean settled = FALSE, outside = FALSE;
		gint64 updated = 0;
		AiGuiRow *row;

		g_object_get(record, "title", &title, "waiting-text", &waits, "provider", &provider, "directory", &directory, "settled", &settled, "external-input", &outside,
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
		/* Somebody else's text is in it: a mark that is never taken off. */
		row->icon = outside ? "security-medium-symbolic" : "chat-message-new-symbolic";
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
	g_autoptr(AiInteraction) asked = ai_thread_record_dup_interaction(record);
	gboolean outside = FALSE;
	guint n = ai_thread_record_get_n_messages(record), i;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	{
		static const struct { const gchar *name; const gchar *label; } facts[] = {
			{ "provider", N_("Provider") }, { "model", N_("Model") }, { "permission", N_("Permission mode") }, { "directory", N_("Folder") },
			{ "branch", N_("Branch") }, { "detail", N_("Why it ended") }, { "schedule-id", N_("Schedule") }
		};
		g_autofree gchar *status = ai_thread_record_dup_status(record);

		ai_gui_card_fact(card, _("Status"), status, tone_of(ai_thread_record_get_state(record)));
		for (i = 0; i < G_N_ELEMENTS(facts); i++)
		{
			g_autofree gchar *value = NULL;

			g_object_get(record, facts[i].name, &value, NULL);
			ai_gui_card_fact(card, _(facts[i].label), value, AI_GUI_TONE_NONE);
		}
	}
	g_object_get(record, "external-input", &outside, NULL);
	ai_gui_card_fact(card, _("Open in"), g_object_get_data(G_OBJECT(record), "holder"), AI_GUI_TONE_WARN);
	if (outside)
		ai_gui_card_text(ai_gui_card_new(page, _("Text from outside")),
		                 _("A webhook, a pull request or a page put words of somebody else into this thread. It asks before it runs a command, "
		                   "uses the network or reads outside its folder, whatever its permission mode."), FALSE, FALSE);
	if (asked != NULL)
	{
		g_autofree gchar *schema = ai_interaction_dup_schema(asked);
		const gchar *command = ai_interaction_get_command(asked), *target = ai_interaction_get_target(asked);

		card = ai_gui_card_new(page, _("It waits for your answer"));
		gtk_widget_add_css_class(ai_gui_card_text(card, ai_interaction_get_title(asked), FALSE, FALSE), "heading");
		if (command != NULL)
			ai_gui_card_text(card, command, TRUE, FALSE);
		if (target != NULL)
			ai_gui_card_text(card, target, TRUE, FALSE);
		ai_gui_card_fact(card, _("In"), ai_interaction_get_cwd(asked), AI_GUI_TONE_DIM);
		if (ai_interaction_get_detail(asked) != NULL)
			ai_gui_card_text(card, ai_interaction_get_detail(asked), FALSE, FALSE);
		if (ai_interaction_get_diff(asked) != NULL)
			ai_gui_card_text(card, ai_interaction_get_diff(asked), TRUE, FALSE);
		for (i = 0; i < ai_interaction_get_n_questions(asked); i++)
		{
			const gchar *text;

			if (ai_interaction_get_question(asked, i, NULL, &text, NULL, NULL, NULL))
				ai_gui_card_text(card, text, FALSE, FALSE);
		}
		if (schema != NULL)
			ai_gui_card_text(card, schema, TRUE, TRUE);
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

/* One answer at a time, to the very question that was shown: the library
 * refuses it when the thread asks something else by then. */
static void
send_answer(AiGuiKit *kit, const gchar *id, AiInteraction *asked)
{
	Order *order = order_new(AI_THREAD_POST_ANSWER, id, NULL);

	order->asked = g_object_ref(asked);
	give(kit, _("Answering"), order);
}

typedef struct
{
	gchar         *id;
	AiInteraction *asked;
	guint          index;     /* of the question that is being put */
} Answer;

static void
answer_free(gpointer data)
{
	g_free(((Answer *)data)->id);
	g_object_unref(((Answer *)data)->asked);
	g_free(data);
}

static Answer *
answer_new(const gchar *id, AiInteraction *asked, guint index)
{
	Answer *answer = g_new0(Answer, 1);

	answer->id = g_strdup(id);
	answer->asked = g_object_ref(asked);
	answer->index = index;
	return answer;
}

static void
on_because(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Answer *answer = data;
	g_autoptr(GError) error = NULL;

	if (ai_interaction_deny(answer->asked, *value != '\0' ? value : NULL, &error))
		send_answer(kit, answer->id, answer->asked);
	else
		ai_gui_kit_say(kit, "%s", error->message);
}

static void
on_option(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Answer *answer = data;
	AiInteractionChoice choice = (AiInteractionChoice)g_ascii_strtoll(value, NULL, 10);
	g_autoptr(GError) error = NULL;

	if (choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
		ai_gui_kit_ask(kit, "panel-thread-because", _("What should it do instead"), NULL, NULL, FALSE, NULL, on_because,
		               answer_new(answer->id, answer->asked, 0), answer_free);
	else if (choice == AI_INTERACTION_CHOICE_DENY)
		on_because(kit, "", data);
	else if (ai_interaction_allow(answer->asked, choice, &error))
		send_answer(kit, answer->id, answer->asked);
	else
		ai_gui_kit_say(kit, "%s", error->message);
}

static void put_question(AiGuiKit *kit, const gchar *id, AiInteraction *asked, guint index);

static void
on_question(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Answer *answer = data;
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	AiMinibuffer *minibuffer = ai_gui_window_get_minibuffer(ai_gui_kit_window(kit));
	GList *marked = ai_minibuffer_get_multiple(minibuffer) ? ai_minibuffer_dup_answers(minibuffer) : NULL, *l;

	for (l = marked; l != NULL; l = l->next)
		g_ptr_array_add(values, g_strdup(ai_candidate_get_value(l->data)));
	g_list_free_full(marked, (GDestroyNotify)ai_candidate_free);
	if (values->len == 0)
		g_ptr_array_add(values, g_strdup(value));
	g_ptr_array_add(values, NULL);
	if (!ai_interaction_set_answer(answer->asked, answer->index, (const gchar *const *)values->pdata, &error))
	{
		ai_gui_kit_say(kit, "%s", error->message);
		return;
	}
	if (answer->index + 1 < ai_interaction_get_n_questions(answer->asked))
		put_question(kit, answer->id, answer->asked, answer->index + 1);
	else if (ai_interaction_submit(answer->asked, &error))
		send_answer(kit, answer->id, answer->asked);
	else
		ai_gui_kit_say(kit, "%s", error->message);
}

static void
put_question(AiGuiKit *kit, const gchar *id, AiInteraction *asked, guint index)
{
	const gchar *header, *text;
	gboolean multiple, free_text, secret;
	GList *candidates = NULL;
	guint i;

	if (!ai_interaction_get_question(asked, index, &header, &text, &multiple, &free_text, &secret))
		return;
	if (secret)
	{
		/* The minibuffer shows what is typed and keeps a history. */
		ai_gui_kit_say(kit, _("It asks for a secret. Answer that in a terminal, with `ai thread answer`."));
		return;
	}
	for (i = 0; i < ai_interaction_get_n_question_choices(asked, index); i++)
	{
		const gchar *label, *description;

		if (ai_interaction_get_question_choice(asked, index, i, &label, &description))
			candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, label, description, label));
	}
	ai_gui_kit_ask(kit, "panel-thread-question", header != NULL && *header != '\0' ? header : _("Answer"), NULL, candidates, !free_text && candidates != NULL,
	               text, on_question, answer_new(id, asked, index), answer_free);
	if (multiple && ai_gui_kit_window(kit) != NULL)
		ai_minibuffer_set_multiple(ai_gui_window_get_minibuffer(ai_gui_kit_window(kit)), TRUE);
}

static void
on_form(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Answer *answer = data;
	g_autofree gchar *text = g_strstrip(g_strdup(value));
	g_auto(GStrv) words = g_strsplit(text, "\n", -1);
	g_autoptr(GError) error = NULL;

	if (ai_thread_answer_words(answer->asked, (const gchar *const *)words, NULL, &error))
		send_answer(kit, answer->id, answer->asked);
	else
		ai_gui_kit_say(kit, "%s", error->message);
}

static void
act_answer(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(AiInteraction) asked = ai_thread_record_dup_interaction(row->data);
	GList *denials = NULL, *candidates = NULL;
	guint i;

	if (asked == NULL)
	{
		ai_gui_kit_say(kit, _("It asks nothing any more"));
		ai_gui_kit_refresh(kit);
		return;
	}
	if (ai_interaction_get_kind(asked) == AI_INTERACTION_QUESTION || ai_interaction_get_kind(asked) == AI_INTERACTION_SECRET)
	{
		put_question(kit, row->id, asked, 0);
		return;
	}
	if (ai_interaction_get_kind(asked) == AI_INTERACTION_ELICITATION)
	{
		ai_gui_kit_write(kit, ai_interaction_get_title(asked), _("One NAME=VALUE on each line; the fields are in the details."), NULL, _("Answer"),
		                 on_form, answer_new(row->id, asked, 0), answer_free);
		return;
	}
	/* What refuses comes first, so that a stray Enter allows nothing. */
	for (i = 0; i < ai_interaction_get_n_options(asked); i++)
	{
		AiInteractionChoice choice;
		const gchar *label;
		g_autofree gchar *value = NULL;
		gboolean denies;

		if (!ai_interaction_get_option(asked, i, &choice, &label))
			continue;
		denies = choice == AI_INTERACTION_CHOICE_DENY || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK;
		value = g_strdup_printf("%d", (gint)choice);
		if (denies)
			denials = g_list_append(denials, ai_candidate_new(AI_CANDIDATE_ACTION, label, NULL, value));
		else
			candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, label, NULL, value));
	}
	ai_gui_kit_ask(kit, "panel-thread-answer", ai_interaction_get_title(asked), NULL, g_list_concat(denials, candidates), TRUE,
	               ai_interaction_get_command(asked) != NULL ? ai_interaction_get_command(asked) : ai_interaction_get_target(asked),
	               on_option, answer_new(row->id, asked, 0), answer_free);
}

/* Open in a window: its turns are that window's. */
static gchar *
why_held(AiGuiKit *kit, AiGuiRow *row)
{
	const gchar *holder = row != NULL ? g_object_get_data(row->data, "holder") : NULL;

	return holder != NULL ? g_strdup_printf(_("it is open in %s; go on there, or close it there first"), holder) : NULL;
}

static gchar *
why_answer(AiGuiKit *kit, AiGuiRow *row)
{
	gchar *held = why_held(kit, row);

	if (held != NULL)
		return held;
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
	{ "m", N_("Say something"), NULL, AI_GUI_ACT_PRIMARY, act_send, why_held },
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
	"threads", N_("Threads"), "chat-message-new-symbolic", "threads", FALSE,
	threads_create, ai_gui_kit_set_session, ai_gui_kit_key
};
