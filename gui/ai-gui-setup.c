/*
 * ai-gui-setup.c - The first page somebody sees
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Draws AiSetupPlan. Nothing is asked of a model, nothing is installed
 * and nobody is signed in: a command that helps is shown to be copied and
 * run by the person, in a terminal they see.
 */

#include "ai-gui-hooks.h"
#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-keys.h"
#include "ai-gui-panel.h"
#include "ai-gui-setup.h"
#include "ai-gui-style.h"

struct _AiGuiSetup
{
	GtkWidget parent_instance;

	AiGuiWindow  *window;     /* borrowed: it holds this */
	AiGuiHub     *hub;
	AiSetupPlan  *plan;
	GCancellable *cancellable;
	gchar        *theme_before;
	gulong        health_id;
	gboolean      saving;

	GtkWidget *box;
	GtkWidget *dots;
	GtkWidget *title;
	GtkWidget *help;
	GtkWidget *list;
	GtkWidget *problem;
	GtkWidget *everywhere;
	GtkWidget *skip;
	GtkWidget *back;
	GtkWidget *next;
};

G_DEFINE_FINAL_TYPE(AiGuiSetup, ai_gui_setup, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_FINISHED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void setup_draw(AiGuiSetup *self);

const gchar *
ai_gui_setup_css(void)
{
	return
	"ai-setup { background: @window_bg_color; }\n"
	".ai-setup-dot { min-width: 7px; min-height: 7px; border-radius: 99px; background: alpha(currentColor, 0.18); }\n"
	".ai-setup-dot.now { background: @accent_color; min-width: 20px; }\n"
	".ai-setup-dot.done { background: alpha(@accent_color, 0.5); }\n"
	".ai-setup-choice { padding: 9px 12px; border-radius: 12px; }\n"
	".ai-setup-choice.chosen { background: alpha(@accent_color, 0.16); }\n"
	".ai-setup-choice .what { font-weight: bold; }\n"
	".ai-setup-choice .why { font-size: 0.88em; opacity: 0.7; }\n"
	".ai-setup-command {\n"
	"  font-family: monospace; font-size: 0.86em; padding: 3px 8px; border-radius: 7px;\n"
	"  background: alpha(currentColor, 0.07);\n"
	"}\n"
	".ai-health-ok { color: @success_color; }\n"
	".ai-health-warning { color: @warning_color; }\n"
	".ai-health-error { color: @error_color; }\n"
	".ai-health-unknown { opacity: 0.4; }\n";
}

static void
leave(AiGuiSetup *self)
{
	g_signal_emit(self, signals[SIGNAL_FINISHED], 0);
}

static void
on_copy_command(GtkButton *button, gpointer user_data)
{
	AiGuiSetup *self = user_data;
	const gchar *command = g_object_get_data(G_OBJECT(button), "ai-command");

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), command);
	ai_gui_window_toast(self->window, "%s", _("Copied. Run it in a terminal, then check again."));
}

static GtkWidget *
state_icon(AiHealthState state)
{
	static const gchar *icons[] = {
		"content-loading-symbolic", "object-select-symbolic", "dialog-warning-symbolic", "dialog-error-symbolic"
	};
	static const gchar *classes[] = {
		"ai-health-unknown", "ai-health-ok", "ai-health-warning", "ai-health-error"
	};
	guint at = MIN((guint)state, G_N_ELEMENTS(icons) - 1);
	GtkWidget *image = gtk_image_new_from_icon_name(icons[at]);

	gtk_widget_add_css_class(image, classes[at]);
	gtk_widget_set_valign(image, GTK_ALIGN_START);
	gtk_widget_set_margin_top(image, 2);
	gtk_accessible_update_property(GTK_ACCESSIBLE(image), GTK_ACCESSIBLE_PROPERTY_LABEL,
		ai_health_state_to_string(state), -1);
	return image;
}

static GtkWidget *
line_label(const gchar *text, const gchar *css_class)
{
	GtkWidget *label = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(label, css_class);
	return label;
}

static void
choose(AiGuiSetup *self, const gchar *value)
{
	AiSetupStep step = ai_setup_plan_get_step(self->plan);
	g_autoptr(GError) error = NULL;

	if (!ai_setup_plan_choose(self->plan, step, value, &error))
		ai_gui_window_toast(self->window, "%s", error->message);
	else if (step == AI_SETUP_STEP_THEME)
		ai_gui_style_set_theme(value);
	else if (step == AI_SETUP_STEP_KEYMAP)
		ai_keymap_set_profile(ai_gui_keys_get_keymap(ai_gui_window_get_keys(self->window)),
			ai_keymap_profile_from_string(value));
}

static void
on_row_selected(GtkListBox *list, GtkListBoxRow *row, gpointer user_data)
{
	AiGuiSetup *self = user_data;
	GtkWidget *child;

	for (child = gtk_widget_get_first_child(self->list); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		if (child == GTK_WIDGET(row))
			gtk_widget_add_css_class(child, "chosen");
		else
			gtk_widget_remove_css_class(child, "chosen");
	}
	if (row != NULL && ai_setup_plan_get_step(self->plan) != AI_SETUP_STEP_AGENTS)
	{
		choose(self, g_object_get_data(G_OBJECT(row), "ai-value"));
		{
			g_autofree gchar *problem = ai_setup_plan_dup_problem(self->plan, ai_setup_plan_get_step(self->plan));

			gtk_label_set_text(GTK_LABEL(self->problem), problem != NULL ? problem : "");
			gtk_widget_set_visible(self->problem, problem != NULL);
		}
	}
}

static GtkWidget *
choice_row(AiGuiSetup *self, const AiSetupChoice *choice, AiSetupStep step)
{
	GtkWidget *row = gtk_list_box_row_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *first = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	const gchar *command = ai_setup_choice_get_fix_command(choice);
	const gchar *detail = ai_setup_choice_get_detail(choice);

	gtk_widget_add_css_class(row, "ai-setup-choice");
	if (step == AI_SETUP_STEP_AGENTS || step == AI_SETUP_STEP_PROVIDER)
		gtk_box_append(GTK_BOX(box), state_icon(ai_setup_choice_get_state(choice)));
	gtk_box_append(GTK_BOX(first), line_label(ai_setup_choice_get_label(choice), "what"));
	if (ai_setup_choice_get_recommended(choice) && step != AI_SETUP_STEP_AGENTS)
	{
		GtkWidget *badge = gtk_label_new(_("recommended"));

		gtk_widget_add_css_class(badge, "ai-key");
		gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(first), badge);
	}
	gtk_box_append(GTK_BOX(lines), first);
	if (detail != NULL && *detail != '\0')
		gtk_box_append(GTK_BOX(lines), line_label(detail, "why"));
	if (command != NULL && step == AI_SETUP_STEP_AGENTS)
	{
		GtkWidget *fix = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		GtkWidget *text = line_label(command, "ai-setup-command");
		GtkWidget *copy = gtk_button_new_from_icon_name("edit-copy-symbolic");

		gtk_label_set_selectable(GTK_LABEL(text), TRUE);
		gtk_widget_add_css_class(copy, "flat");
		gtk_widget_set_tooltip_text(copy, _("Copy the command"));
		g_object_set_data_full(G_OBJECT(copy), "ai-command", g_strdup(command), g_free);
		g_signal_connect(copy, "clicked", G_CALLBACK(on_copy_command), self);
		gtk_box_append(GTK_BOX(fix), text);
		gtk_box_append(GTK_BOX(fix), copy);
		gtk_box_append(GTK_BOX(lines), fix);
	}
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(box), lines);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
	g_object_set_data_full(G_OBJECT(row), "ai-value", g_strdup(ai_setup_choice_get_value(choice)), g_free);
	return row;
}

/* What is ready is what most people want: it is chosen until they say
 * otherwise. */
static void
choose_recommended(AiGuiSetup *self, AiSetupStep step)
{
	GList *choices;
	GList *iter;

	if (ai_setup_plan_get_choice(self->plan, step) != NULL)
		return;
	choices = ai_setup_plan_list_choices(self->plan, step);
	for (iter = choices; iter != NULL; iter = iter->next)
		if (ai_setup_choice_get_recommended(iter->data))
		{
			ai_setup_plan_choose(self->plan, step, ai_setup_choice_get_value(iter->data), NULL);
			break;
		}
	g_list_free_full(choices, (GDestroyNotify)ai_setup_choice_unref);
}

static void
setup_draw(AiGuiSetup *self)
{
	AiSetupStep step = ai_setup_plan_get_step(self->plan);
	GList *choices;
	g_autofree gchar *problem = NULL;
	GtkListBoxRow *selected = NULL;
	GtkWidget *child;
	GList *iter;
	guint i;

	if (step == AI_SETUP_STEP_PROVIDER || step == AI_SETUP_STEP_MODEL)
		choose_recommended(self, step);
	choices = ai_setup_plan_list_choices(self->plan, step);
	problem = ai_setup_plan_dup_problem(self->plan, step);
	g_signal_handlers_block_by_func(self->list, G_CALLBACK(on_row_selected), self);
	gtk_list_box_remove_all(GTK_LIST_BOX(self->list));
	gtk_label_set_text(GTK_LABEL(self->title), ai_setup_plan_get_step_title(self->plan, step));
	gtk_label_set_text(GTK_LABEL(self->help), ai_setup_plan_get_step_help(self->plan, step));
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(self->list),
		step == AI_SETUP_STEP_AGENTS || step == AI_SETUP_STEP_REVIEW ? GTK_SELECTION_NONE : GTK_SELECTION_BROWSE);
	for (iter = choices; iter != NULL; iter = iter->next)
	{
		GtkWidget *row = choice_row(self, iter->data, step);

		gtk_list_box_append(GTK_LIST_BOX(self->list), row);
		if (ai_setup_choice_get_selected(iter->data) && step != AI_SETUP_STEP_AGENTS)
		{
			selected = GTK_LIST_BOX_ROW(row);
			gtk_widget_add_css_class(row, "chosen");
		}
	}
	g_list_free_full(choices, (GDestroyNotify)ai_setup_choice_unref);
	if (step == AI_SETUP_STEP_REVIEW)
	{
		g_autofree gchar *summary = ai_setup_plan_dup_summary(self->plan);
		GtkWidget *label = line_label(summary, "ai-setup-summary");

		gtk_widget_set_margin_start(label, 12);
		gtk_widget_set_margin_end(label, 12);
		gtk_widget_set_margin_top(label, 12);
		gtk_widget_set_margin_bottom(label, 12);
		gtk_list_box_append(GTK_LIST_BOX(self->list), label);
	}
	if (selected != NULL)
		gtk_list_box_select_row(GTK_LIST_BOX(self->list), selected);
	g_signal_handlers_unblock_by_func(self->list, G_CALLBACK(on_row_selected), self);

	gtk_label_set_text(GTK_LABEL(self->problem), problem != NULL ? problem : "");
	gtk_widget_set_visible(self->problem, problem != NULL);
	gtk_widget_set_visible(self->everywhere, step == AI_SETUP_STEP_REVIEW);
	gtk_widget_set_visible(self->back, step != AI_SETUP_STEP_AGENTS);
	gtk_button_set_label(GTK_BUTTON(self->next), step == AI_SETUP_STEP_REVIEW ? _("Start") : _("Next"));
	for (child = gtk_widget_get_first_child(self->dots), i = 0; child != NULL;
		child = gtk_widget_get_next_sibling(child), i++)
	{
		gtk_widget_remove_css_class(child, "now");
		gtk_widget_remove_css_class(child, "done");
		if (i == (guint)step)
			gtk_widget_add_css_class(child, "now");
		else if (i < (guint)step)
			gtk_widget_add_css_class(child, "done");
	}
}

/* ---- Health ---- */

static void
take_health(AiGuiSetup *self)
{
	GList *answers = ai_provider_health_monitor_list(ai_gui_hub_get_health(self->hub));
	AiSetupStep step = ai_setup_plan_get_step(self->plan);

	ai_setup_plan_set_health(self->plan, answers);
	g_list_free_full(answers, (GDestroyNotify)ai_provider_health_unref);
	/* only where it shows: a choice being made must not jump */
	if (step == AI_SETUP_STEP_AGENTS || step == AI_SETUP_STEP_PROVIDER)
		setup_draw(self);
}

static void
on_health_changed(AiProviderHealthMonitor *health, const gchar *name, gpointer user_data)
{
	take_health(user_data);
}

static void
on_check_again(GtkButton *button, gpointer user_data)
{
	AiGuiSetup *self = user_data;
	AiProviderHealthMonitor *health = ai_gui_hub_get_health(self->hub);

	if (!ai_provider_health_monitor_is_checking(health))
		ai_provider_health_monitor_check_all_async(health, self->cancellable, NULL, NULL);
}

/* ---- Buttons ---- */

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSetup) self = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *theme;

	self->saving = FALSE;
	gtk_widget_set_sensitive(self->box, TRUE);
	if (!ai_setup_plan_save_finish(AI_SETUP_PLAN(source), result, &error))
	{
		ai_gui_window_toast(self->window, "%s", error->message);
		return;
	}
	/* settings.json has the theme once it was saved, so it has to have
	 * this one; the rest is read from config.yaml again. */
	theme = ai_setup_plan_get_choice(self->plan, AI_SETUP_STEP_THEME);
	if (theme != NULL)
		ai_gui_window_set_theme(self->window, theme);
	g_clear_pointer(&self->theme_before, g_free);
	ai_gui_hub_reload_config(self->hub);
	/* The conversation behind this page was made before there was an
	 * answer to who should have it. */
	{
		AiGuiSession *session = ai_gui_window_get_session(self->window);
		const gchar *provider = ai_setup_plan_get_choice(self->plan, AI_SETUP_STEP_PROVIDER);
		const gchar *model = ai_setup_plan_get_choice(self->plan, AI_SETUP_STEP_MODEL);
		AiPermissionMode mode;

		if (session != NULL && provider != NULL && ai_gui_session_get_open(session) &&
			ai_thread_get_n_blocks(ai_gui_session_get_thread(session)) == 0)
		{
			ai_gui_session_switch_provider(session, provider,
				model != NULL && !g_str_equal(model, "default") ? model : NULL, NULL);
			if (ai_permission_mode_from_string(
				ai_setup_plan_get_choice(self->plan, AI_SETUP_STEP_PERMISSIONS), &mode))
				ai_gui_session_set_access_mode(session, mode, NULL);
		}
	}
	leave(self);
}

static void
on_next(GtkButton *button, gpointer user_data)
{
	AiGuiSetup *self = user_data;
	g_autoptr(GError) error = NULL;

	if (ai_setup_plan_get_step(self->plan) == AI_SETUP_STEP_REVIEW)
	{
		if (self->saving)
			return;
		self->saving = TRUE;
		gtk_widget_set_sensitive(self->box, FALSE);
		ai_setup_plan_save_async(self->plan,
			gtk_check_button_get_active(GTK_CHECK_BUTTON(self->everywhere)) ? NULL : "ai-gui",
			self->cancellable, on_saved, g_object_ref(self));
		return;
	}
	if (!ai_setup_plan_next(self->plan, &error))
	{
		gtk_label_set_text(GTK_LABEL(self->problem), error->message);
		gtk_widget_set_visible(self->problem, TRUE);
		return;
	}
	setup_draw(self);
}

static void
on_back(GtkButton *button, gpointer user_data)
{
	AiGuiSetup *self = user_data;

	if (ai_setup_plan_back(self->plan))
		setup_draw(self);
}

/* Nothing is saved; what was tried out is put back. */
static void
on_skip(GtkButton *button, gpointer user_data)
{
	AiGuiSetup *self = user_data;

	if (self->theme_before != NULL)
		ai_gui_style_set_theme(self->theme_before);
	ai_gui_keys_reload(ai_gui_window_get_keys(self->window), ai_gui_hub_get_config(self->hub));
	leave(self);
}

GtkWidget *
ai_gui_setup_new(AiGuiWindow *window)
{
	AiGuiSetup *self = g_object_new(AI_GUI_TYPE_SETUP, NULL);
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	GtkWidget *clamp = adw_clamp_new();
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *again = gtk_button_new_with_label(_("Check again"));
	GtkWidget *space = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	guint i;

	self->window = window;
	self->hub = g_object_ref(ai_gui_window_get_hub(window));
	self->plan = ai_setup_plan_new(ai_gui_hub_get_catalog(self->hub));
	self->cancellable = g_cancellable_new();
	self->theme_before = g_strdup(ai_gui_style_get_theme());
	/* what is in force is what is offered first */
	ai_setup_plan_choose(self->plan, AI_SETUP_STEP_THEME, self->theme_before, NULL);
	ai_setup_plan_choose(self->plan, AI_SETUP_STEP_KEYMAP,
		ai_config_get_keymap(ai_gui_hub_get_config(self->hub), "ai-gui"), NULL);

	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), adw_window_title_new(_("First steps"), NULL));
	self->skip = gtk_button_new_with_label(_("Skip"));
	gtk_widget_add_css_class(self->skip, "flat");
	g_signal_connect(self->skip, "clicked", G_CALLBACK(on_skip), self);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), self->skip);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);

	self->dots = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_halign(self->dots, GTK_ALIGN_CENTER);
	for (i = 0; i < AI_SETUP_N_STEPS; i++)
	{
		GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		gtk_widget_add_css_class(dot, "ai-setup-dot");
		gtk_box_append(GTK_BOX(self->dots), dot);
	}
	self->title = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->title, "title-2");
	gtk_label_set_wrap(GTK_LABEL(self->title), TRUE);
	gtk_label_set_justify(GTK_LABEL(self->title), GTK_JUSTIFY_CENTER);
	self->help = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->help, "dim-label");
	gtk_label_set_wrap(GTK_LABEL(self->help), TRUE);
	gtk_label_set_justify(GTK_LABEL(self->help), GTK_JUSTIFY_CENTER);

	self->list = gtk_list_box_new();
	gtk_widget_add_css_class(self->list, "ai-card");
	gtk_widget_set_valign(self->list, GTK_ALIGN_START);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->list), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Choices"), -1);
	g_signal_connect(self->list, "row-selected", G_CALLBACK(on_row_selected), self);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), self->list);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_widget_set_vexpand(scroller, TRUE);

	self->problem = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(self->problem), TRUE);
	gtk_label_set_xalign(GTK_LABEL(self->problem), 0.0f);
	gtk_widget_add_css_class(self->problem, "ai-health-warning");
	self->everywhere = gtk_check_button_new_with_label(_("For ai and ai-tui as well, not only for this window"));

	self->back = gtk_button_new_with_label(_("Back"));
	g_signal_connect(self->back, "clicked", G_CALLBACK(on_back), self);
	self->next = gtk_button_new_with_label(_("Next"));
	gtk_widget_add_css_class(self->next, "suggested-action");
	g_signal_connect(self->next, "clicked", G_CALLBACK(on_next), self);
	g_signal_connect(again, "clicked", G_CALLBACK(on_check_again), self);
	gtk_widget_add_css_class(again, "flat");
	gtk_widget_set_hexpand(space, TRUE);
	gtk_box_append(GTK_BOX(buttons), again);
	gtk_box_append(GTK_BOX(buttons), space);
	gtk_box_append(GTK_BOX(buttons), self->back);
	gtk_box_append(GTK_BOX(buttons), self->next);

	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(self->box, 16);
	gtk_widget_set_margin_end(self->box, 16);
	gtk_widget_set_margin_top(self->box, 10);
	gtk_widget_set_margin_bottom(self->box, 18);
	gtk_box_append(GTK_BOX(self->box), self->dots);
	gtk_box_append(GTK_BOX(self->box), self->title);
	gtk_box_append(GTK_BOX(self->box), self->help);
	gtk_box_append(GTK_BOX(self->box), scroller);
	gtk_box_append(GTK_BOX(self->box), self->problem);
	gtk_box_append(GTK_BOX(self->box), self->everywhere);
	gtk_box_append(GTK_BOX(self->box), buttons);
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 620);
	adw_clamp_set_child(ADW_CLAMP(clamp), self->box);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), clamp);
	gtk_widget_set_parent(toolbar, GTK_WIDGET(self));

	self->health_id = g_signal_connect(ai_gui_hub_get_health(self->hub), "changed", G_CALLBACK(on_health_changed), self);
	on_check_again(NULL, self);
	take_health(self);
	setup_draw(self);
	return GTK_WIDGET(self);
}

static void
ai_gui_setup_dispose(GObject *object)
{
	AiGuiSetup *self = AI_GUI_SETUP(object);
	GtkWidget *child;

	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	if (self->hub != NULL)
		g_clear_signal_handler(&self->health_id, ai_gui_hub_get_health(self->hub));
	while ((child = gtk_widget_get_first_child(GTK_WIDGET(self))) != NULL)
		gtk_widget_unparent(child);
	g_clear_object(&self->cancellable);
	g_clear_object(&self->plan);
	g_clear_object(&self->hub);
	g_clear_pointer(&self->theme_before, g_free);
	G_OBJECT_CLASS(ai_gui_setup_parent_class)->dispose(object);
}

static void
ai_gui_setup_class_init(AiGuiSetupClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_setup_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "ai-setup");
	signals[SIGNAL_FINISHED] = g_signal_new("finished", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_setup_init(AiGuiSetup *self)
{
}
