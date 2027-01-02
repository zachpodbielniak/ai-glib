/*
 * ai-gui-panel-schedules.c - Prompts that run by themselves
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The window edits schedules and never runs them: `ai schedule run` or
 * systemd does, and when neither is there the panel says so.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	GList   *list;
	gboolean runs;     /* somebody carries them out */
} Listed;

/* What to do with a schedule, on a thread. */
typedef struct
{
	gchar  *what;
	gchar  *id;
	gchar  *value;
	gchar  *prompt;
	gchar  *directory;
	gchar  *provider;
	gchar  *permission;
} Order;

static void
listed_free(gpointer data)
{
	g_list_free_full(((Listed *)data)->list, g_object_unref);
	g_free(data);
}

static void
order_free(gpointer data)
{
	Order *order = data;

	g_free(order->what);
	g_free(order->id);
	g_free(order->value);
	g_free(order->prompt);
	g_free(order->directory);
	g_free(order->provider);
	g_free(order->permission);
	g_free(order);
}

static Order *
order_new(const gchar *what, const gchar *id, const gchar *value)
{
	Order *order = g_new0(Order, 1);

	order->what = g_strdup(what);
	order->id = g_strdup(id);
	order->value = g_strdup(value);
	return order;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiScheduler) scheduler = ai_scheduler_new(NULL);
	g_autoptr(GError) problem = NULL;
	Listed *listed = g_new0(Listed, 1);

	listed->list = ai_scheduler_list(scheduler, &problem);
	listed->runs = ai_scheduler_is_claimed(scheduler);
	if (problem == NULL)
		return listed;
	listed_free(listed);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static gpointer
do_order(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;
	g_autoptr(AiScheduler) scheduler = ai_scheduler_new(NULL);
	gint64 now = g_get_real_time();
	g_autoptr(AiSchedule) schedule = NULL;
	gboolean fine;

	if (strcmp(order->what, "pause") == 0)
		return GINT_TO_POINTER(ai_scheduler_pause(scheduler, order->id, error));
	if (strcmp(order->what, "resume") == 0)
		return GINT_TO_POINTER(ai_scheduler_resume(scheduler, order->id, now, error));
	if (strcmp(order->what, "remove") == 0)
		return GINT_TO_POINTER(ai_scheduler_remove(scheduler, order->id, error));
	if (strcmp(order->what, "run") == 0)
		return GINT_TO_POINTER(ai_scheduler_trigger(scheduler, order->id, "manual", NULL, now, error));
	if (strcmp(order->what, "new") == 0)
	{
		schedule = ai_schedule_new(order->prompt);
		g_object_set(schedule, "directory", order->directory, "provider", order->provider, NULL);
		if (!ai_schedule_set_permission(schedule, order->permission, error))
			return NULL;
		fine = ai_schedule_set_when(schedule, order->value, now, error);
	}
	else
	{
		/* Read, change, write: somebody else's change in between is an
		 * error from save() and not lost. */
		schedule = ai_scheduler_find(scheduler, order->id, error);
		if (schedule == NULL)
			return NULL;
		fine = TRUE;
		if (strcmp(order->what, "when") == 0)
			fine = ai_schedule_set_when(schedule, order->value, now, error);
		else if (strcmp(order->what, "permission") == 0)
			fine = ai_schedule_set_permission(schedule, order->value, error);
		else if (strcmp(order->what, "allow-network") == 0 || strcmp(order->what, "resume-at-reset") == 0)
			g_object_set(schedule, order->what, strcmp(order->value, "true") == 0, NULL);
		else
			g_object_set(schedule, order->what, order->value, NULL);
	}
	return GINT_TO_POINTER(fine && ai_scheduler_save(scheduler, schedule, error));
}

static void
on_ordered(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	ai_gui_kit_refresh(kit);
}

static void
give(AiGuiKit *kit, const gchar *doing, Order *order)
{
	ai_gui_kit_act(kit, doing, do_order, order, order_free, on_ordered, NULL);
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	Listed *listed = result;
	GPtrArray *rows;
	GList *l;
	gint64 now = g_get_real_time();
	g_autofree gchar *caption = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (listed->list == NULL)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "alarm-symbolic", _("Nothing is scheduled"),
		                      _("A schedule asks something at a time of its own, with no window open. n makes one."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (l = listed->list; l != NULL; l = l->next)
	{
		AiSchedule *schedule = l->data;
		g_autofree gchar *name = NULL;
		g_autofree gchar *prompt = NULL;
		g_autofree gchar *when = ai_schedule_dup_when(schedule);
		g_autofree gchar *status = ai_schedule_dup_status(schedule, now);
		g_autofree gchar *about = g_strdup_printf("%s \xc2\xb7 %s", when, status);
		AiScheduleState state = ai_schedule_get_state(schedule);
		AiGuiRow *row;

		g_object_get(schedule, "name", &name, "prompt", &prompt, NULL);
		row = ai_gui_row_new(ai_schedule_get_id(schedule), name != NULL && *name != '\0' ? name : prompt, about);
		row->icon = ai_schedule_get_kind(schedule) == AI_SCHEDULE_KIND_EVENT ? "media-playlist-shuffle-symbolic" : "alarm-symbolic";
		row->dim = state != AI_SCHEDULE_STATE_ACTIVE;
		if (ai_schedule_get_running_id(schedule) != NULL)
			ai_gui_row_set_badge(row, _("running"), AI_GUI_TONE_WORK);
		else
			ai_gui_row_set_badge(row, ai_schedule_state_to_string(state), state == AI_SCHEDULE_STATE_ACTIVE ? AI_GUI_TONE_OK : AI_GUI_TONE_DIM);
		ai_gui_row_set_data(row, g_object_ref(schedule), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = listed->runs ? g_strdup_printf(ngettext_gui("%u schedule", "%u schedules", rows->len), rows->len)
		: g_strdup(_("Nothing runs them now. `ai schedule run` does, or the units `ai schedule units` writes."));
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_update_detail(kit);
}

static void
on_refresh(AiGuiKit *kit)
{
	ai_gui_kit_show_loading(kit, _("Reading the schedules\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_list, NULL, NULL, on_listed, listed_free);
}

/* AiSchedule:allow-network, in the words the library documents it with. */
static const gchar *
network_words(void)
{
	return _("A run that a webhook or a pull request starts has somebody else's text in it, which could tell it to send your files somewhere. "
	         "It asks before it runs a command, fetches a page or reads outside its directory, unless you allow it.");
}

static void
on_run_clicked(GtkButton *button, gpointer user_data)
{
	AiGuiKit *kit = user_data;

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "threads", g_object_get_data(G_OBJECT(button), "thread"));
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	static const AiGuiTone tones[] = {
		AI_GUI_TONE_WORK, AI_GUI_TONE_WARN, AI_GUI_TONE_OK, AI_GUI_TONE_BAD, AI_GUI_TONE_DIM, AI_GUI_TONE_DIM, AI_GUI_TONE_DIM
	};
	AiSchedule *schedule = row->data;
	GtkWidget *page = ai_gui_card_page(), *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *details = ai_schedule_dup_details(schedule, g_get_real_time());
	guint i, n = ai_schedule_get_n_runs(schedule);
	gboolean network = FALSE, resume = FALSE;

	g_object_get(schedule, "prompt", &prompt, "allow-network", &network, "resume-at-reset", &resume, NULL);
	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_text(card, prompt, FALSE, FALSE);
	ai_gui_card_details(ai_gui_card_new(page, _("Details")), details);
	card = ai_gui_card_new(page, _("When something stands in the way"));
	ai_gui_card_fact(card, _("Text from outside starts a run"), network ? _("it keeps its permission mode") : _("it asks first"),
	                 network ? AI_GUI_TONE_WARN : AI_GUI_TONE_NONE);
	ai_gui_card_text(card, network_words(), FALSE, TRUE);
	ai_gui_card_fact(card, _("A usage limit is reached"), resume ? _("it goes on by itself, once, when it is over") : _("it stops there"), AI_GUI_TONE_NONE);
	if (n == 0)
		return page;
	card = ai_gui_card_new(page, _("Runs"));
	for (i = n; i > 0 && n - i < 30; i--)
	{
		const gchar *trigger, *thread, *detail;
		gint64 started;
		AiScheduleOutcome outcome;
		g_autofree gchar *when = NULL;
		g_autofree gchar *line = NULL;
		GtkWidget *button;

		if (!ai_schedule_get_run(schedule, i - 1, NULL, &trigger, NULL, &started, NULL, &outcome, &thread, &detail))
			continue;
		when = ai_gui_kit_dup_time(started);
		line = g_strdup_printf("%s \xc2\xb7 %s%s%s", when != NULL ? when : "?", trigger != NULL ? trigger : "", detail != NULL && *detail != '\0' ? " \xc2\xb7 " : "",
		                       detail != NULL ? detail : "");
		button = ai_gui_card_button(card, line, "chat-message-new-symbolic", G_CALLBACK(on_run_clicked), kit);
		gtk_widget_set_hexpand(gtk_widget_get_next_sibling(gtk_widget_get_first_child(gtk_button_get_child(GTK_BUTTON(button)))), TRUE);
		gtk_box_append(GTK_BOX(gtk_button_get_child(GTK_BUTTON(button))),
		               ai_gui_badge_new(ai_schedule_outcome_to_string(outcome), tones[MIN((guint)outcome, G_N_ELEMENTS(tones) - 1)]));
		g_object_set_data_full(G_OBJECT(button), "thread", g_strdup(thread), g_free);
		gtk_widget_set_sensitive(button, thread != NULL && *thread != '\0');
	}
	return page;
}

/* ---- changing ----------------------------------------------------------------------------- */

static void
act_pause(AiGuiKit *kit, AiGuiRow *row)
{
	gboolean paused = ai_schedule_get_state(row->data) == AI_SCHEDULE_STATE_PAUSED;

	give(kit, paused ? _("Resuming") : _("Pausing"), order_new(paused ? "resume" : "pause", row->id, NULL));
}

static void
on_yes(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Order *order = data;

	give(kit, verb, order_new(order->what, order->id, NULL));
}

static void
act_run(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *prompt = NULL;
	g_autofree gchar *provider = NULL;
	g_autofree gchar *permission = NULL;
	g_autofree gchar *text = NULL;

	g_object_get(row->data, "prompt", &prompt, "provider", &provider, "permission", &permission, NULL);
	text = g_strdup_printf(_("%s\n\nIt runs on %s with the permission mode %s, and is paid for or counted as any turn is."), prompt,
	                       provider != NULL ? provider : _("the default provider"), permission != NULL ? permission : "supervised");
	ai_gui_kit_confirm(kit, _("Run this now?"), text, _("Run it now"), FALSE, on_yes, order_new("run", row->id, NULL), order_free);
}

static void
act_remove(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *details = ai_schedule_dup_details(row->data, g_get_real_time());
	g_autofree gchar *text = g_strdup_printf(_("%s\n\nIts history goes too. The threads it started stay."), details);

	ai_gui_kit_confirm(kit, _("Delete this schedule?"), text, _("Delete it"), TRUE, on_yes, order_new("remove", row->id, NULL), order_free);
}

static void
on_value(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = data;

	give(kit, _("Saving"), order_new(order->what, order->id, value));
}

static void
on_value_true(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	on_value(kit, "true", data);
}

static GList *
modes(void)
{
	static const AiPermissionMode all[] = {
		AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_PLAN, AI_PERMISSION_MODE_ACCEPT_EDITS, AI_PERMISSION_MODE_AUTO, AI_PERMISSION_MODE_FULL_ACCESS
	};
	GList *candidates = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(all); i++)
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, ai_permission_mode_get_label(all[i]),
		                           ai_permission_mode_get_description(all[i]), ai_permission_mode_to_string(all[i])));
	return candidates;
}

static void
on_field(AiGuiKit *kit, const gchar *value, gpointer data)
{
	AiSchedule *schedule = data;
	const gchar *id = ai_schedule_get_id(schedule);
	g_autofree gchar *now = NULL;

	if (strcmp(value, "when") == 0)
	{
		now = ai_schedule_dup_when(schedule);
		ai_gui_kit_ask(kit, "panel-schedule-when", _("When"), now, NULL, FALSE, ai_schedule_when_help(), on_value, order_new("when", id, NULL), order_free);
	}
	else if (strcmp(value, "permission") == 0)
		ai_gui_kit_ask(kit, "panel-schedule-permission", _("What may it do without asking"), NULL, modes(), TRUE,
		               _("Nobody is there to ask: what is not allowed waits for you"), on_value, order_new("permission", id, NULL), order_free);
	else if (strcmp(value, "allow-network") == 0 || strcmp(value, "resume-at-reset") == 0)
	{
		gboolean on = FALSE;
		gboolean network = strcmp(value, "allow-network") == 0;

		g_object_get(schedule, value, &on, NULL);
		/* Switched off at once; switched on after it was read. */
		if (on || !network)
			give(kit, _("Saving"), order_new(value, id, on ? "false" : "true"));
		else
			ai_gui_kit_confirm(kit, _("Let text from outside use this schedule's permissions?"), network_words(), _("Allow it"), TRUE, on_value_true,
			                   order_new(value, id, NULL), order_free);
	}
	else
	{
		g_object_get(schedule, value, &now, NULL);
		if (strcmp(value, "prompt") == 0)
			ai_gui_kit_write(kit, _("What it asks"), _("Ctrl+Enter saves it."), now, _("Save"), on_value, order_new("prompt", id, NULL), order_free);
		else
			ai_gui_kit_ask(kit, "panel-schedule-value", value, now, NULL, FALSE, NULL, on_value, order_new(value, id, NULL), order_free);
	}
}

static void
act_edit(AiGuiKit *kit, AiGuiRow *row)
{
	static const struct { const gchar *label; const gchar *name; } fields[] = {
		{ N_("What it asks"), "prompt" }, { N_("When"), "when" }, { N_("Name"), "name" }, { N_("What it may do"), "permission" },
		{ N_("Folder"), "directory" }, { N_("Provider"), "provider" }, { N_("Model"), "model" },
		{ N_("Commands and network for text from outside"), "allow-network" }, { N_("Go on when a usage limit is over"), "resume-at-reset" }
	};
	GList *candidates = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(fields); i++)
	{
		g_autofree gchar *now = NULL;

		if (strcmp(fields[i].name, "when") == 0)
			now = ai_schedule_dup_when(row->data);
		else if (i >= G_N_ELEMENTS(fields) - 2)
		{
			gboolean on = FALSE;

			g_object_get(row->data, fields[i].name, &on, NULL);
			now = g_strdup(on ? _("on") : _("off"));
		}
		else
			g_object_get(row->data, fields[i].name, &now, NULL);
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, _(fields[i].label), now, fields[i].name));
	}
	ai_gui_kit_ask(kit, "panel-schedule-field", _("Change"), NULL, candidates, TRUE, NULL, on_field, g_object_ref(row->data), g_object_unref);
}

/* ---- making one: what, when, how freely --------------------------------------------------------- */

static void
on_create(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Order *from = data, *order = order_new("new", NULL, from->value);

	order->prompt = g_strdup(from->prompt);
	order->directory = g_strdup(from->directory);
	order->provider = g_strdup(from->provider);
	order->permission = g_strdup(from->permission);
	give(kit, _("Saving the schedule"), order);
}

static Order *
order_copy(const Order *from)
{
	Order *order = order_new("new", NULL, from->value);

	order->prompt = g_strdup(from->prompt);
	order->directory = g_strdup(from->directory);
	order->provider = g_strdup(from->provider);
	order->permission = g_strdup(from->permission);
	return order;
}

static void
on_new_permission(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = order_copy(data);
	g_autoptr(AiSchedule) preview = ai_schedule_new(order->prompt);
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	gint64 at;
	guint i;

	g_free(order->permission);
	order->permission = g_strdup(value);
	if (!ai_schedule_set_when(preview, order->value, g_get_real_time(), &error))
	{
		ai_gui_kit_say(kit, "%s", error->message);
		order_free(order);
		return;
	}
	g_string_append_printf(text, "%s\n\n", order->prompt);
	g_string_append_printf(text, _("In %s\nOn %s, permission mode %s\n\nIt would run at:\n"), order->directory,
	                       order->provider != NULL ? order->provider : _("the default provider"), order->permission);
	at = ai_schedule_get_next_us(preview);
	for (i = 0; i < 4 && at > 0; i++)
	{
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(at / G_USEC_PER_SEC);
		g_autofree gchar *line = when != NULL ? g_date_time_format(when, "%a %e %b %Y %H:%M") : NULL;

		g_string_append_printf(text, "  %s\n", line != NULL ? line : "?");
		at = ai_schedule_compute_next(preview, at);
	}
	g_string_append(text, _("\nEach run is paid for or counted as a turn is."));
	ai_gui_kit_confirm(kit, _("Make this schedule?"), text->str, _("Make it"), FALSE, on_create, order, order_free);
}

static void
on_new_when(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = order_copy(data);
	g_autoptr(AiSchedule) check = ai_schedule_new(order->prompt);
	g_autoptr(GError) error = NULL;

	if (!ai_schedule_set_when(check, value, g_get_real_time(), &error))
	{
		ai_gui_kit_say(kit, "%s", error->message);
		ai_gui_kit_ask(kit, "panel-schedule-when", _("When"), value, NULL, FALSE, ai_schedule_when_help(), on_new_when, order, order_free);
		return;
	}
	g_free(order->value);
	order->value = g_strdup(value);
	ai_gui_kit_ask(kit, "panel-schedule-permission", _("What may it do without asking"), NULL, modes(), TRUE,
	               _("Nobody is there to ask: what is not allowed waits for you"), on_new_permission, order, order_free);
}

static void
on_new_prompt(AiGuiKit *kit, const gchar *value, gpointer data)
{
	AiGuiSession *session = ai_gui_kit_session(kit);
	Order *order;

	if (*value == '\0')
		return;
	order = order_new("new", NULL, NULL);
	order->prompt = g_strdup(value);
	order->directory = session != NULL ? g_strdup(ai_gui_session_get_working_directory(session)) : g_strdup(g_get_home_dir());
	order->provider = session != NULL ? g_strdup(ai_gui_session_get_provider_id(session)) : NULL;
	ai_gui_kit_ask(kit, "panel-schedule-when", _("When"), NULL, NULL, FALSE, ai_schedule_when_help(), on_new_when, order, order_free);
}

static void
act_new(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_write(kit, _("What should it ask?"), _("Each run begins without knowing of this conversation."), NULL, _("Choose when"),
	                 on_new_prompt, NULL, NULL);
}

static void
act_threads(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "threads", NULL);
}

static gchar *
why_pause(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_schedule_get_state(row->data) == AI_SCHEDULE_STATE_ACTIVE ? NULL : g_strdup("");
}

static gchar *
why_resume(AiGuiKit *kit, AiGuiRow *row)
{
	return row != NULL && ai_schedule_get_state(row->data) == AI_SCHEDULE_STATE_PAUSED ? NULL : g_strdup("");
}

static const AiGuiAct ACTS[] = {
	{ "SPC", N_("Pause"), NULL, AI_GUI_ACT_PRIMARY, act_pause, why_pause },
	{ "SPC", N_("Resume"), NULL, AI_GUI_ACT_PRIMARY, act_pause, why_resume },
	{ "e", N_("Edit"), NULL, AI_GUI_ACT_PRIMARY, act_edit, NULL },
	{ "R", N_("Run now"), NULL, AI_GUI_ACT_PRIMARY, act_run, NULL },
	{ "x", N_("Delete"), NULL, AI_GUI_ACT_DANGER, act_remove, NULL },
	{ "n", N_("New schedule"), "list-add-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_new, NULL },
	{ "t", N_("Threads they started"), NULL, AI_GUI_ACT_PANEL, act_threads, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static GtkWidget *
schedules_create(AiGuiWindow *window, const gchar *argument)
{
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, NULL, NULL);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_interval(kit, 20);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_schedules = {
	"schedules", N_("Schedules"), "alarm-symbolic", "schedules", FALSE,
	schedules_create, ai_gui_kit_set_session, ai_gui_kit_key
};
