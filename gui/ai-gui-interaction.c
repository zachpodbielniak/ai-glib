/*
 * ai-gui-interaction.c - Somebody asks, and the answer is given here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every string on a card comes from an agent.  It is drawn as text, whole,
 * and what it asks for is never shortened: a command that does not fit
 * scrolls.  The rules about an answer are in gui/ai-gui-waiting.c and in
 * the library; each way to answer goes through dock_may_answer().
 */

#include <string.h>

#include "ai-gui-content.h"
#include "ai-gui-draft.h"
#include "ai-gui-i18n.h"
#include "ai-gui-interaction.h"
#include "ai-gui-markdown.h"
#include "ai-gui-panel.h"
#include "ai-gui-session.h"
#include "ai-gui-toolcard.h"

/* A question, or one member of a form, and the widgets with its answer. */
typedef struct
{
	gchar     *name;            /* of a form's member */
	gchar     *type;
	gboolean   required;
	gboolean   multiple;
	GPtrArray *checks;          /* GtkCheckButton, label as data "ai-value" */
	GtkWidget *entry;           /* words, or a number */
	GtkWidget *toggle;          /* yes or no */
} Field;

struct _AiGuiInteractionDock
{
	GtkWidget parent_instance;

	GtkWidget     *box;
	AiGuiWaiting  *waiting;
	gulong         waiting_id;
	GObject       *owner;        /* weak */
	AiInteraction *current;
	GtkWidget     *card;
	GtkWidget     *words_row;
	GtkWidget     *words;
	GtkWidget     *problem;
	GtkWidget     *who;
	GPtrArray     *fields;
	guint          tick_id;
};

G_DEFINE_FINAL_TYPE(AiGuiInteractionDock, ai_gui_interaction_dock, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_NOTICE,
	SIGNAL_SHOW_OWNER,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void dock_sync(AiGuiInteractionDock *self);

static void
field_free(gpointer data)
{
	Field *field = data;

	g_free(field->name);
	g_free(field->type);
	g_clear_pointer(&field->checks, g_ptr_array_unref);
	g_free(field);
}

/* ================================================================
 * Answering
 * ================================================================ */

static gboolean
dock_may_answer(AiGuiInteractionDock *self)
{
	return self->current != NULL &&
	       ai_gui_waiting_may_answer(self->waiting, self->current, g_get_monotonic_time());
}

static void
dock_problem(
	AiGuiInteractionDock *self,
	const gchar          *text
){
	if (self->problem == NULL)
		return;
	gtk_label_set_text(GTK_LABEL(self->problem), text != NULL ? text : "");
	gtk_widget_set_visible(self->problem, text != NULL);
}

/* An answer that fits nothing leaves the question open and says why. */
static void
dock_done(
	AiGuiInteractionDock *self,
	gboolean              taken,
	const GError         *error
){
	if (!taken && error != NULL)
		dock_problem(self, error->message);
}

static void
dock_allow(
	AiGuiInteractionDock *self,
	AiInteractionChoice   choice
){
	g_autoptr(GError) error = NULL;
	g_autoptr(AiInteraction) current = NULL;

	if (!dock_may_answer(self))
		return;
	current = g_object_ref(self->current);
	dock_done(self, ai_interaction_allow(current, choice, &error), error);
}

static void
dock_deny(
	AiGuiInteractionDock *self,
	const gchar          *words
){
	g_autoptr(GError) error = NULL;
	g_autoptr(AiInteraction) current = NULL;

	if (!dock_may_answer(self))
		return;
	current = g_object_ref(self->current);
	if (words != NULL && *words == '\0')
		words = NULL;
	dock_done(self, ai_interaction_deny(current, words, &error), error);
}

static void
on_option(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;
	AiInteractionChoice choice = (AiInteractionChoice)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "ai-choice"));

	if (choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
	{
		gboolean show = !gtk_widget_get_visible(self->words_row);

		gtk_widget_set_visible(self->words_row, show);
		if (show)
			gtk_widget_grab_focus(self->words);
		return;
	}
	if (choice == AI_INTERACTION_CHOICE_DENY)
		dock_deny(self, NULL);
	else
		dock_allow(self, choice);
}

static void
on_words_entered(
	GtkWidget *widget,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;

	dock_deny(self, gtk_editable_get_text(GTK_EDITABLE(self->words)));
}

static void
on_stop_all(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;
	g_autoptr(AiInteraction) current = NULL;

	if (!dock_may_answer(self))
		return;
	current = g_object_ref(self->current);
	ai_interaction_cancel(current, NULL);
}

static void
on_show_owner(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;
	GObject *owner = self->current != NULL ? ai_gui_waiting_get_owner(self->waiting, self->current) : NULL;
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));

	if (owner == NULL)
		return;
	g_signal_emit(self, signals[SIGNAL_SHOW_OWNER], 0, owner);
	if (AI_GUI_IS_SESSION(owner) && AI_GUI_IS_WINDOW(root))
	{
		g_autofree gchar *line = g_strdup_printf("switch-session %s", ai_gui_session_get_id(AI_GUI_SESSION(owner)));

		ai_actions_run(ai_gui_window_get_actions(AI_GUI_WINDOW(root)), line);
	}
}

/* ---- questions ---- */

static gchar **
field_values(const Field *field)
{
	g_autoptr(GPtrArray) values = g_ptr_array_new();
	guint i;

	for (i = 0; field->checks != NULL && i < field->checks->len; i++)
	{
		GtkWidget *check = g_ptr_array_index(field->checks, i);

		if (gtk_check_button_get_active(GTK_CHECK_BUTTON(check)) && g_object_get_data(G_OBJECT(check), "ai-value") != NULL)
			g_ptr_array_add(values, g_strdup(g_object_get_data(G_OBJECT(check), "ai-value")));
	}
	if (field->entry != NULL)
	{
		const gchar *text = gtk_editable_get_text(GTK_EDITABLE(field->entry));

		if (*text != '\0' && (field->multiple || values->len == 0))
			g_ptr_array_add(values, g_strdup(text));
	}
	g_ptr_array_add(values, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&values), FALSE);
}

static void
submit_questions(AiGuiInteractionDock *self)
{
	g_autoptr(AiInteraction) current = g_object_ref(self->current);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < self->fields->len; i++)
	{
		g_auto(GStrv) values = field_values(g_ptr_array_index(self->fields, i));

		if (values[0] != NULL && !ai_interaction_set_answer(current, i, (const gchar * const *)values, &error))
		{
			dock_done(self, FALSE, error);
			return;
		}
	}
	dock_done(self, ai_interaction_submit(current, &error), error);
}

/* ---- forms ---- */

static void
submit_form(AiGuiInteractionDock *self)
{
	g_autoptr(AiInteraction) current = g_object_ref(self->current);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *json = NULL;
	guint i;

	json_builder_begin_object(builder);
	for (i = 0; i < self->fields->len; i++)
	{
		const Field *field = g_ptr_array_index(self->fields, i);
		g_auto(GStrv) values = NULL;

		if (field->toggle != NULL)
		{
			json_builder_set_member_name(builder, field->name);
			json_builder_add_boolean_value(builder, gtk_switch_get_active(GTK_SWITCH(field->toggle)));
			continue;
		}
		values = field_values(field);
		if (field->multiple)
		{
			guint j;

			json_builder_set_member_name(builder, field->name);
			json_builder_begin_array(builder);
			for (j = 0; values[j] != NULL; j++)
				json_builder_add_string_value(builder, values[j]);
			json_builder_end_array(builder);
			continue;
		}
		if (values[0] == NULL)
			continue;
		json_builder_set_member_name(builder, field->name);
		if (g_strcmp0(field->type, "integer") == 0 || g_strcmp0(field->type, "number") == 0)
		{
			gchar *end = NULL;
			gdouble number = g_ascii_strtod(values[0], &end);

			/* What is not a number is sent as written: the library says
			 * which field is wrong, in one place for every frontend. */
			if (end == values[0] || *end != '\0')
				json_builder_add_string_value(builder, values[0]);
			else if (g_strcmp0(field->type, "integer") == 0 && number == (gdouble)(gint64)number)
				json_builder_add_int_value(builder, (gint64)number);
			else
				json_builder_add_double_value(builder, number);
			continue;
		}
		json_builder_add_string_value(builder, values[0]);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	json = json_generator_to_data(generator, NULL);
	dock_done(self, ai_interaction_submit_form(current, json, &error), error);
}

static void
on_submit(
	GtkWidget *widget,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;

	if (!dock_may_answer(self))
		return;
	dock_problem(self, NULL);
	if (ai_interaction_get_kind(self->current) == AI_INTERACTION_ELICITATION)
		submit_form(self);
	else
		submit_questions(self);
}

static void
on_open_page(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiInteractionDock *self = user_data;
	g_autoptr(AiInteraction) current = NULL;
	g_autoptr(GtkUriLauncher) launcher = NULL;
	g_autoptr(GError) error = NULL;
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));

	if (!dock_may_answer(self))
		return;
	current = g_object_ref(self->current);
	launcher = gtk_uri_launcher_new(ai_interaction_get_url(current));
	gtk_uri_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL, NULL);
	dock_done(self, ai_interaction_submit_form(current, NULL, &error), error);
}

/* ================================================================
 * Drawing a card
 * ================================================================ */

static GtkWidget *
add_label(
	GtkWidget   *box,
	const gchar *text,
	const gchar *css,
	gboolean     monospace
){
	GtkWidget *label = ai_gui_text_label_new(monospace);
	g_autofree gchar *folded = ai_gui_fold(text);

	gtk_label_set_text(GTK_LABEL(label), folded);
	if (css != NULL)
		gtk_widget_add_css_class(label, css);
	gtk_box_append(GTK_BOX(box), label);
	return label;
}

/* Whole, and never in the way: what is long scrolls in its own box. */
static void
add_scrolled(
	GtkWidget   *box,
	GtkWidget   *child,
	gint         most,
	const gchar *css
){
	GtkWidget *scroller = ai_gui_bounded_scroller_new(child, most);

	gtk_widget_add_css_class(scroller, css);
	gtk_box_append(GTK_BOX(box), scroller);
}

static GtkWidget *
add_button(
	GtkWidget   *bar,
	const gchar *words,
	GCallback    clicked,
	gpointer     user_data
){
	GtkWidget *button = gtk_button_new();
	GtkWidget *label = gtk_label_new(words);

	/* An engine's words can be long: they wrap rather than hide the end. */
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 46);
	gtk_button_set_child(GTK_BUTTON(button), label);
	gtk_widget_add_css_class(button, "ai-answer");
	g_signal_connect(button, "clicked", clicked, user_data);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), button);
	return button;
}

/* The key that gives an answer while the card has the keyboard. */
static const gchar *
choice_key(AiInteractionChoice choice)
{
	switch (choice)
	{
		case AI_INTERACTION_CHOICE_ALLOW_ONCE:    return "y";
		case AI_INTERACTION_CHOICE_ALLOW_SESSION: return "s";
		case AI_INTERACTION_CHOICE_ALLOW_ALWAYS:  return "a";
		case AI_INTERACTION_CHOICE_DENY:          return "n";
		case AI_INTERACTION_CHOICE_DENY_FEEDBACK: return "r";
		case AI_INTERACTION_CHOICE_NONE:
		default:                                  return NULL;
	}
}

/* A lasting option's button: short, since what it covers is on the card. */
#define OPTION_SHORT (32)

static const gchar *
option_words(
	AiInteraction       *interaction,
	guint                option,
	AiInteractionChoice  choice,
	const gchar         *label
){
	g_autoptr(AiApprovalRule) rule = ai_gui_stored_rule(interaction, option);
	gboolean lasts = choice == AI_INTERACTION_CHOICE_ALLOW_SESSION || choice == AI_INTERACTION_CHOICE_ALLOW_ALWAYS;

	if (rule == NULL && (!lasts || g_utf8_strlen(label, -1) <= OPTION_SHORT))
		return label;
	return choice == AI_INTERACTION_CHOICE_ALLOW_SESSION ? _("For this session") : _("Always in this project");
}

/*
 * What a yes that lasts would cover, before it is chosen.  Two kinds of
 * them: what ai-glib keeps, where the rule itself is shown, and what the
 * engine offered, where its words are all there is.
 */
static void
build_lasting(
	AiGuiInteractionDock *self,
	GtkWidget            *box
){
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(AiApprovalRule) rule = NULL;
	const gchar *source = ai_interaction_get_source(self->current);
	guint n_names = 0;
	guint i;

	for (i = 0; i < ai_interaction_get_n_options(self->current); i++)
	{
		AiInteractionChoice choice = AI_INTERACTION_CHOICE_NONE;
		const gchar *label = NULL;
		g_autoptr(AiApprovalRule) kept = NULL;

		if (!ai_interaction_get_option(self->current, i, &choice, &label) ||
		    (choice != AI_INTERACTION_CHOICE_ALLOW_SESSION && choice != AI_INTERACTION_CHOICE_ALLOW_ALWAYS))
			continue;
		kept = ai_gui_stored_rule(self->current, i);
		if (kept != NULL)
		{
			/* One request has one rule: the two differ in how long. */
			g_string_append_printf(names, "%s\xe2\x80\x9c%s\xe2\x80\x9d", n_names > 0 ? _(" and ") : "",
				option_words(self->current, i, choice, label));
			n_names++;
			g_set_object(&rule, kept);
			continue;
		}
		{
			g_autofree gchar *words = g_strdup_printf(
				_("\xe2\x80\x9c%s\xe2\x80\x9d is the answer %s offers, in its own words. It remembers that by itself and "
				"decides what it covers, which can be more than this request."),
				label, source != NULL ? source : _("the agent"));

			add_label(box, words, "ai-ask-lasting", FALSE);
		}
	}
	if (rule == NULL)
		return;
	{
		g_autofree gchar *words = NULL;
		GtkWidget *value;

		switch (ai_approval_rule_get_kind(rule))
		{
			case AI_APPROVAL_RULE_COMMAND:
				words = g_strdup_printf(_("%s: this exact command, in %s, and no other"), names->str,
					ai_approval_rule_get_cwd(rule));
				break;
			case AI_APPROVAL_RULE_PATH:
				words = g_strdup_printf(_("%s: %s on this file, and on no other"), names->str,
					ai_approval_rule_get_tool(rule));
				break;
			case AI_APPROVAL_RULE_TOOL:
			default:
				words = g_strdup_printf(_("%s: every use of this tool in this project, whatever it is given"), names->str);
				break;
		}
		add_label(box, words, "ai-ask-lasting", FALSE);
		value = ai_gui_text_label_new(TRUE);
		{
			g_autofree gchar *folded = ai_gui_fold(ai_approval_rule_get_value(rule));

			gtk_label_set_text(GTK_LABEL(value), folded);
		}
		add_scrolled(box, value, 120, "ai-ask-rule");
	}
}

/* The refusals, or the rest: a no comes first, and none of them is made to
 * look like the one to press. */
static void
build_options_of(
	AiGuiInteractionDock *self,
	GtkWidget            *bar,
	gboolean              refusals
){
	guint i;

	for (i = 0; i < ai_interaction_get_n_options(self->current); i++)
	{
		AiInteractionChoice choice = AI_INTERACTION_CHOICE_NONE;
		const gchar *label = NULL;
		GtkWidget *button;

		if (!ai_interaction_get_option(self->current, i, &choice, &label) || label == NULL ||
		    (choice == AI_INTERACTION_CHOICE_DENY || choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK) != refusals)
			continue;
		button = add_button(bar, option_words(self->current, i, choice, label), G_CALLBACK(on_option), self);
		g_object_set_data(G_OBJECT(button), "ai-choice", GINT_TO_POINTER(choice));
		if (choice_key(choice) != NULL)
		{
			g_autofree gchar *tip = g_strdup_printf(_("%s (%s, with the keyboard in here)"), label, choice_key(choice));

			gtk_widget_set_tooltip_text(button, tip);
		}
	}
}

static void
build_options(
	AiGuiInteractionDock *self,
	GtkWidget            *bar
){
	build_options_of(self, bar, TRUE);
	build_options_of(self, bar, FALSE);

	self->words_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	self->words = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(self->words), _("What to do instead"));
	gtk_widget_set_hexpand(self->words, TRUE);
	g_signal_connect(self->words, "activate", G_CALLBACK(on_words_entered), self);
	gtk_box_append(GTK_BOX(self->words_row), self->words);
	{
		GtkWidget *button = gtk_button_new_with_label(_("Refuse, and say so"));

		gtk_widget_add_css_class(button, "ai-answer");
		g_signal_connect(button, "clicked", G_CALLBACK(on_words_entered), self);
		gtk_box_append(GTK_BOX(self->words_row), button);
	}
	gtk_widget_set_visible(self->words_row, FALSE);
}

static void
build_permission(
	AiGuiInteractionDock *self,
	GtkWidget            *box
){
	const gchar *command = ai_interaction_get_command(self->current);
	const gchar *target = ai_interaction_get_target(self->current);
	const gchar *diff = ai_interaction_get_diff(self->current);
	const gchar *detail = ai_interaction_get_detail(self->current);
	const gchar *url = ai_interaction_get_url(self->current);
	const gchar *cwd = ai_interaction_get_cwd(self->current);

	if (command != NULL && *command != '\0')
	{
		GtkWidget *label = ai_gui_text_label_new(TRUE);
		g_autofree gchar *folded = ai_gui_fold(command);

		gtk_label_set_text(GTK_LABEL(label), folded);
		add_scrolled(box, label, 200, "ai-ask-command");
	}
	if (target != NULL && *target != '\0')
		add_label(box, target, "ai-ask-target", TRUE);
	if (url != NULL && *url != '\0')
		add_label(box, url, "ai-ask-target", TRUE);

	/* Where a request says that it wants more than its command shows. */
	if (detail != NULL && *detail != '\0')
		add_label(box, detail, NULL, FALSE);
	if (diff != NULL && *diff != '\0')
	{
		g_autoptr(AiDiff) parsed = ai_diff_new_from_patch(diff, -1, NULL);

		if (parsed != NULL && ai_diff_get_n_files(parsed) > 0)
		{
			add_scrolled(box, ai_gui_diff_text_new(parsed), 260, "ai-ask-diff");
		}
		else
		{
			GtkWidget *label = ai_gui_text_label_new(TRUE);

			gtk_label_set_text(GTK_LABEL(label), diff);
			add_scrolled(box, label, 260, "ai-ask-diff");
		}
	}
	if (cwd != NULL && *cwd != '\0')
	{
		g_autofree gchar *words = g_strdup_printf(_("in %s"), cwd);

		add_label(box, words, "ai-caption", FALSE);
	}
}

static void
on_choose_file_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) entry = user_data;
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
	g_autofree gchar *path = file != NULL ? g_file_get_path(file) : NULL;

	if (path != NULL)
	{
		const gchar *have = gtk_editable_get_text(GTK_EDITABLE(entry));
		g_autofree gchar *both = *have != '\0' ? g_strdup_printf("%s %s", have, path) : g_strdup(path);

		gtk_editable_set_text(GTK_EDITABLE(entry), both);
	}
}

/* An answer may be a file: its path is what the agent reads. */
static void
on_choose_file(
	GtkButton *button,
	gpointer   user_data
){
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));

	gtk_file_dialog_open(dialog, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL,
		on_choose_file_done, g_object_ref(user_data));
}

static GtkWidget *
add_choice(
	AiGuiInteractionDock *self,
	GtkWidget            *box,
	Field                *field,
	const gchar          *label,
	const gchar          *description,
	const gchar          *value
){
	GtkWidget *check = gtk_check_button_new();
	GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *words = gtk_label_new(label);

	gtk_label_set_xalign(GTK_LABEL(words), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(words), TRUE);
	gtk_box_append(GTK_BOX(column), words);
	if (description != NULL && *description != '\0')
	{
		words = gtk_label_new(description);
		gtk_label_set_xalign(GTK_LABEL(words), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(words), TRUE);
		gtk_widget_add_css_class(words, "ai-caption");
		gtk_box_append(GTK_BOX(column), words);
	}
	gtk_check_button_set_child(GTK_CHECK_BUTTON(check), column);
	gtk_widget_add_css_class(check, "ai-ask-choice");
	g_object_set_data_full(G_OBJECT(check), "ai-value", g_strdup(value), g_free);
	if (!field->multiple && field->checks->len > 0)
		gtk_check_button_set_group(GTK_CHECK_BUTTON(check), g_ptr_array_index(field->checks, 0));
	g_ptr_array_add(field->checks, check);
	gtk_box_append(GTK_BOX(box), check);
	return check;
}

static void
build_questions(
	AiGuiInteractionDock *self,
	GtkWidget            *box
){
	guint i;
	guint j;

	for (i = 0; i < ai_interaction_get_n_questions(self->current); i++)
	{
		Field *field = g_new0(Field, 1);
		const gchar *header = NULL;
		const gchar *text = NULL;
		gboolean free_text = FALSE;
		gboolean secret = FALSE;
		guint n = ai_interaction_get_n_question_choices(self->current, i);

		ai_interaction_get_question(self->current, i, &header, &text, &field->multiple, &free_text, &secret);
		field->checks = g_ptr_array_new();
		g_ptr_array_add(self->fields, field);
		if (header != NULL && *header != '\0')
			add_label(box, header, "ai-caption", FALSE);
		if (text != NULL && *text != '\0')
			add_label(box, text, "ai-ask-question", FALSE);
		if (field->multiple && n > 1)
			add_label(box, _("As many as apply"), "ai-caption", FALSE);
		for (j = 0; j < n; j++)
		{
			const gchar *label = NULL;
			const gchar *description = NULL;

			if (ai_interaction_get_question_choice(self->current, i, j, &label, &description))
				add_choice(self, box, field, label, description, label);
		}
		if (free_text || n == 0)
		{
			GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

			field->entry = secret ? gtk_password_entry_new() : gtk_entry_new();
			if (!secret)
				gtk_entry_set_placeholder_text(GTK_ENTRY(field->entry), n > 0 ? _("Something else") : _("Your answer"));
			else
				gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(field->entry), TRUE);
			gtk_accessible_update_property(GTK_ACCESSIBLE(field->entry), GTK_ACCESSIBLE_PROPERTY_LABEL,
				text != NULL ? text : _("Your answer"), -1);
			gtk_widget_set_hexpand(field->entry, TRUE);
			gtk_box_append(GTK_BOX(row), field->entry);
			if (!secret)
			{
				GtkWidget *button = gtk_button_new_from_icon_name("mail-attachment-symbolic");

				gtk_widget_add_css_class(button, "flat");
				gtk_widget_set_tooltip_text(button, _("Name a file"));
				g_signal_connect(button, "clicked", G_CALLBACK(on_choose_file), field->entry);
				gtk_box_append(GTK_BOX(row), button);
			}
			gtk_box_append(GTK_BOX(box), row);
		}
	}
}

static const gchar *
schema_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : NULL;
}

static JsonArray *
schema_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
schema_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static gboolean
array_has(
	JsonArray   *array,
	const gchar *value
){
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonNode *node = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING &&
		    g_strcmp0(json_node_get_string(node), value) == 0)
			return TRUE;
	}
	return FALSE;
}

/* "enum", or "oneOf" and "anyOf" with a title for each. */
static void
build_choices(
	AiGuiInteractionDock *self,
	GtkWidget            *box,
	Field                *field,
	JsonObject           *schema,
	JsonObject           *of
){
	static const gchar *const TITLED[] = { "oneOf", "anyOf", NULL };
	JsonArray *plain = schema_array(of, "enum");
	const gchar *one = schema_string(schema, "default");
	JsonArray *many = schema_array(schema, "default");
	guint i;
	guint t;

	for (i = 0; plain != NULL && i < json_array_get_length(plain); i++)
	{
		JsonNode *node = json_array_get_element(plain, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
		{
			const gchar *value = json_node_get_string(node);
			GtkWidget *check = add_choice(self, box, field, value, NULL, value);

			if (g_strcmp0(value, one) == 0 || array_has(many, value))
				gtk_check_button_set_active(GTK_CHECK_BUTTON(check), TRUE);
		}
	}
	for (t = 0; plain == NULL && TITLED[t] != NULL; t++)
	{
		JsonArray *titled = schema_array(of, TITLED[t]);

		for (i = 0; titled != NULL && i < json_array_get_length(titled); i++)
		{
			JsonNode *node = json_array_get_element(titled, i);
			JsonObject *item = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
			const gchar *value = schema_string(item, "const");
			const gchar *title = schema_string(item, "title");

			if (value != NULL)
			{
				GtkWidget *check = add_choice(self, box, field, title != NULL ? title : value, NULL, value);

				if (g_strcmp0(value, one) == 0 || array_has(many, value))
					gtk_check_button_set_active(GTK_CHECK_BUTTON(check), TRUE);
			}
		}
	}
}

static void
build_form(
	AiGuiInteractionDock *self,
	GtkWidget            *box
){
	g_autofree gchar *json = ai_interaction_dup_schema(self->current);
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;
	JsonObject *properties;
	JsonArray *required;
	GList *names;
	GList *at;

	if (json == NULL || !json_parser_load_from_data(parser, json, -1, NULL))
		return;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return;
	properties = schema_object(json_node_get_object(root), "properties");
	required = schema_array(json_node_get_object(root), "required");
	if (properties == NULL)
		return;
	names = json_object_get_members(properties);
	for (at = names; at != NULL; at = at->next)
	{
		const gchar *name = at->data;
		JsonObject *schema = schema_object(properties, name);
		const gchar *type = schema_string(schema, "type");
		const gchar *title = schema_string(schema, "title");
		const gchar *description = schema_string(schema, "description");
		JsonNode *preset = schema != NULL ? json_object_get_member(schema, "default") : NULL;
		Field *field;
		g_autofree gchar *words = NULL;

		if (schema == NULL)
			continue;
		field = g_new0(Field, 1);
		field->name = g_strdup(name);
		field->type = g_strdup(type);
		field->required = array_has(required, name);
		field->checks = g_ptr_array_new();
		g_ptr_array_add(self->fields, field);
		words = g_strdup_printf("%s%s", title != NULL ? title : name, field->required ? "" : _(" (optional)"));
		add_label(box, words, "ai-ask-question", FALSE);
		if (description != NULL)
			add_label(box, description, "ai-caption", FALSE);

		if (g_strcmp0(type, "boolean") == 0)
		{
			field->toggle = gtk_switch_new();
			gtk_widget_set_halign(field->toggle, GTK_ALIGN_START);
			gtk_accessible_update_property(GTK_ACCESSIBLE(field->toggle), GTK_ACCESSIBLE_PROPERTY_LABEL, words, -1);
			if (preset != NULL && JSON_NODE_HOLDS_VALUE(preset) && json_node_get_value_type(preset) == G_TYPE_BOOLEAN)
				gtk_switch_set_active(GTK_SWITCH(field->toggle), json_node_get_boolean(preset));
			gtk_box_append(GTK_BOX(box), field->toggle);
			continue;
		}
		if (g_strcmp0(type, "array") == 0)
		{
			field->multiple = TRUE;
			build_choices(self, box, field, schema, schema_object(schema, "items"));
			continue;
		}
		build_choices(self, box, field, schema, schema);
		if (field->checks->len > 0)
			continue;
		field->entry = gtk_entry_new();
		gtk_accessible_update_property(GTK_ACCESSIBLE(field->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, words, -1);
		if (g_strcmp0(type, "integer") == 0 || g_strcmp0(type, "number") == 0)
			gtk_entry_set_input_purpose(GTK_ENTRY(field->entry), GTK_INPUT_PURPOSE_NUMBER);
		if (preset != NULL && JSON_NODE_HOLDS_VALUE(preset))
		{
			if (json_node_get_value_type(preset) == G_TYPE_STRING)
			{
				gtk_editable_set_text(GTK_EDITABLE(field->entry), json_node_get_string(preset));
			}
			else
			{
				g_autofree gchar *number = json_to_string(preset, FALSE);

				gtk_editable_set_text(GTK_EDITABLE(field->entry), number);
			}
		}
		gtk_box_append(GTK_BOX(box), field->entry);
	}
	g_list_free(names);
}

/* The moment it is on screen is when it starts to count. */
static gboolean
on_card_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiInteractionDock *self = AI_GUI_INTERACTION_DOCK(widget);

	if (self->current != NULL && self->card != NULL && !gtk_widget_get_mapped(self->card))
		return G_SOURCE_CONTINUE;
	self->tick_id = 0;
	if (self->current != NULL)
		ai_gui_waiting_shown(self->waiting, self->current, g_get_monotonic_time());
	return G_SOURCE_REMOVE;
}

static const gchar *
kind_icon(AiInteractionKind kind)
{
	switch (kind)
	{
		case AI_INTERACTION_PERMISSION:  return "changes-prevent-symbolic";
		case AI_INTERACTION_PLAN:        return "view-list-symbolic";
		case AI_INTERACTION_SECRET:      return "dialog-password-symbolic";
		case AI_INTERACTION_QUESTION:
		case AI_INTERACTION_ELICITATION:
		default:                         return "dialog-question-symbolic";
	}
}

/* Who asks, and how many wait: more can come while this one is up. */
static void
dock_sync_who(AiGuiInteractionDock *self)
{
	const gchar *agent = ai_interaction_get_agent(self->current);
	const gchar *source = ai_interaction_get_source(self->current);
	guint n = ai_gui_waiting_count(self->waiting, NULL);
	g_autoptr(GString) who = g_string_new(NULL);

	if (agent != NULL)
		g_string_append_printf(who, "%s, ", agent);
	g_string_append(who, source != NULL && g_strcmp0(source, "local") != 0 ? source : _("a tool of this program"));
	if (n > 1)
		g_string_append_printf(who, " \xc2\xb7 1 of %u", n);
	gtk_label_set_text(GTK_LABEL(self->who), who->str);
}

static void
dock_build(AiGuiInteractionDock *self)
{
	AiInteractionKind kind = ai_interaction_get_kind(self->current);
	GObject *owner = ai_gui_waiting_get_owner(self->waiting, self->current);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *bar = adw_wrap_box_new();
	GtkWidget *label;
	GtkWidget *icon;
	GtkWidget *button;

	self->card = box;
	gtk_widget_add_css_class(box, "ai-ask");
	gtk_widget_set_focusable(box, TRUE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(box), GTK_ACCESSIBLE_PROPERTY_LABEL,
		ai_interaction_get_title(self->current), -1);

	icon = gtk_image_new_from_icon_name(kind_icon(kind));
	gtk_widget_add_css_class(icon, "ai-ask-icon");
	gtk_widget_set_valign(icon, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(head), icon);
	label = ai_gui_text_label_new(FALSE);
	gtk_label_set_text(GTK_LABEL(label), ai_interaction_get_title(self->current));
	gtk_widget_add_css_class(label, "ai-card-title");
	gtk_widget_set_hexpand(label, TRUE);
	gtk_box_append(GTK_BOX(head), label);
	self->who = label = gtk_label_new(NULL);
	dock_sync_who(self);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(label, "ai-caption");
	gtk_widget_set_valign(label, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(head), label);
	gtk_box_append(GTK_BOX(box), head);

	/* From another conversation: said first, and how to get there. */
	if (owner != NULL && owner != self->owner)
	{
		g_autofree gchar *words = g_strdup_printf(_("In another conversation: %s"),
			AI_GUI_IS_SESSION(owner) ? ai_gui_session_get_title(AI_GUI_SESSION(owner))
				: g_object_get_data(owner, "ai-title") != NULL
					? (const gchar *)g_object_get_data(owner, "ai-title") : "unnamed");

		button = gtk_button_new_with_label(words);
		gtk_label_set_ellipsize(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "ai-more");
		gtk_widget_set_halign(button, GTK_ALIGN_START);
		gtk_widget_set_tooltip_text(button, _("Go to it"));
		g_signal_connect(button, "clicked", G_CALLBACK(on_show_owner), self);
		gtk_box_append(GTK_BOX(box), button);
	}

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(bar), 6);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(bar), 6);
	switch (kind)
	{
		case AI_INTERACTION_PERMISSION:
			build_permission(self, box);
			build_lasting(self, box);
			build_options(self, bar);
			break;
		case AI_INTERACTION_PLAN:
		{
			AiPlan *plan = ai_interaction_get_plan(self->current);
			g_autofree gchar *markdown = plan != NULL ? ai_plan_to_markdown(plan) : NULL;
			GtkWidget *prose = ai_gui_markdown_new();

			ai_gui_markdown_set_text(AI_GUI_MARKDOWN(prose), markdown);
			add_scrolled(box, prose, 300, "ai-ask-plan");
			build_options(self, bar);
			break;
		}
		case AI_INTERACTION_ELICITATION:
		{
			const gchar *url = ai_interaction_get_url(self->current);
			const gchar *detail = ai_interaction_get_detail(self->current);

			if (detail != NULL && *detail != '\0')
				add_label(box, detail, NULL, FALSE);
			if (url != NULL && *url != '\0')
			{
				add_label(box, url, "ai-ask-target", TRUE);
				if (ai_gui_content_link_kind(url) == AI_GUI_LINK_WEB)
					add_button(bar, _("Open this page"), G_CALLBACK(on_open_page), self);
			}
			else
			{
				GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

				build_form(self, body);
				add_scrolled(box, body, 420, "ai-ask-body");
				add_button(bar, _("Answer"), G_CALLBACK(on_submit), self);
			}
			button = add_button(bar, _("Decline"), G_CALLBACK(on_option), self);
			g_object_set_data(G_OBJECT(button), "ai-choice", GINT_TO_POINTER(AI_INTERACTION_CHOICE_DENY));
			break;
		}
		case AI_INTERACTION_QUESTION:
		case AI_INTERACTION_SECRET:
		default:
		{
			GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

			build_questions(self, body);
			add_scrolled(box, body, 420, "ai-ask-body");
			add_button(bar, _("Answer"), G_CALLBACK(on_submit), self);
			button = add_button(bar, _("Do not answer"), G_CALLBACK(on_option), self);
			g_object_set_data(G_OBJECT(button), "ai-choice", GINT_TO_POINTER(AI_INTERACTION_CHOICE_DENY));
			break;
		}
	}
	button = add_button(bar, _("Stop"), G_CALLBACK(on_stop_all), self);
	gtk_widget_set_tooltip_text(button, _("Refuse this and end the turn"));

	self->problem = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(self->problem), TRUE);
	gtk_label_set_xalign(GTK_LABEL(self->problem), 0.0f);
	gtk_widget_add_css_class(self->problem, "error");
	gtk_widget_set_visible(self->problem, FALSE);
	gtk_box_append(GTK_BOX(box), self->problem);
	gtk_box_append(GTK_BOX(box), bar);
	if (self->words_row != NULL)
		gtk_box_append(GTK_BOX(box), self->words_row);
	gtk_box_append(GTK_BOX(self->box), box);
	if (self->tick_id == 0)
		self->tick_id = gtk_widget_add_tick_callback(GTK_WIDGET(self), on_card_tick, NULL, NULL);
	gtk_accessible_announce(GTK_ACCESSIBLE(self), ai_interaction_get_title(self->current),
		GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
}

static void
dock_sync(AiGuiInteractionDock *self)
{
	AiInteraction *next = self->owner != NULL ? ai_gui_waiting_get_oldest(self->waiting, self->owner) : NULL;

	if (next == NULL)
		next = ai_gui_waiting_get_oldest(self->waiting, NULL);

	/* The card on screen stays until it is answered: another one sliding
	 * under a pointer that is already moving is how a wrong yes is given. */
	if (self->current != NULL && ai_gui_waiting_get_owner(self->waiting, self->current) != NULL &&
	    (next == NULL || ai_gui_waiting_get_owner(self->waiting, self->current) == self->owner ||
	     ai_gui_waiting_get_owner(self->waiting, next) != self->owner))
		next = self->current;
	if (next == self->current && (next == NULL) == (self->card == NULL))
	{
		if (next != NULL)
			dock_sync_who(self);
		return;
	}
	g_set_object(&self->current, next);
	g_ptr_array_set_size(self->fields, 0);
	self->words_row = NULL;
	self->words = NULL;
	self->problem = NULL;
	if (self->card != NULL)
		gtk_box_remove(GTK_BOX(self->box), self->card);
	self->card = NULL;
	gtk_widget_set_visible(GTK_WIDGET(self), next != NULL);
	if (next != NULL)
		dock_build(self);
}

/* ================================================================
 * What the actions and the window call
 * ================================================================ */

AiInteraction *
ai_gui_interaction_dock_get_current(AiGuiInteractionDock *self)
{
	g_return_val_if_fail(AI_GUI_IS_INTERACTION_DOCK(self), NULL);
	return self->current;
}

gboolean
ai_gui_interaction_dock_focus(AiGuiInteractionDock *self)
{
	g_return_val_if_fail(AI_GUI_IS_INTERACTION_DOCK(self), FALSE);

	if (self->card == NULL)
		return FALSE;
	/* To what has to be filled in, or to the card for its keys. */
	if (self->fields->len > 0)
	{
		Field *field = g_ptr_array_index(self->fields, 0);

		if (field->checks != NULL && field->checks->len > 0)
			return gtk_widget_grab_focus(g_ptr_array_index(field->checks, 0));
		if (field->entry != NULL)
			return gtk_widget_grab_focus(field->entry);
		if (field->toggle != NULL)
			return gtk_widget_grab_focus(field->toggle);
	}
	return gtk_widget_grab_focus(self->card);
}

void
ai_gui_interaction_dock_answer(
	AiGuiInteractionDock *self,
	AiGuiAnswer           answer,
	const gchar          *words
){
	static const AiInteractionChoice ONCE[] = {
		AI_INTERACTION_CHOICE_ALLOW_ONCE, AI_INTERACTION_CHOICE_ALLOW_SESSION, AI_INTERACTION_CHOICE_NONE };
	static const AiInteractionChoice LASTING[] = {
		AI_INTERACTION_CHOICE_ALLOW_ALWAYS, AI_INTERACTION_CHOICE_ALLOW_SESSION, AI_INTERACTION_CHOICE_NONE };
	const AiInteractionChoice *wanted = answer == AI_GUI_ANSWER_ALWAYS ? LASTING : ONCE;
	AiInteractionKind kind;
	guint i;

	g_return_if_fail(AI_GUI_IS_INTERACTION_DOCK(self));

	if (self->current == NULL)
	{
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, _("Nothing is waiting for you."));
		return;
	}
	if (answer == AI_GUI_ANSWER_DENY)
	{
		dock_deny(self, words);
		return;
	}
	kind = ai_interaction_get_kind(self->current);
	if (kind != AI_INTERACTION_PERMISSION && kind != AI_INTERACTION_PLAN)
	{
		ai_gui_interaction_dock_focus(self);
		return;
	}
	for (i = 0; wanted[i] != AI_INTERACTION_CHOICE_NONE; i++)
	{
		if (!ai_interaction_has_option(self->current, wanted[i]))
			continue;
		dock_allow(self, wanted[i]);
		return;
	}
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, answer == AI_GUI_ANSWER_ALWAYS
		? _("This cannot be allowed for good: it is asked about each time.") : _("This cannot be allowed with one key."));
}

void
ai_gui_interaction_dock_set_owner(
	AiGuiInteractionDock *self,
	GObject              *owner
){
	g_return_if_fail(AI_GUI_IS_INTERACTION_DOCK(self));

	if (self->owner == owner)
		return;
	g_set_weak_pointer(&self->owner, owner);

	/* The card says whose it is, so it is made again. */
	g_clear_object(&self->current);
	dock_sync(self);
}

/* Plain letters, while the card itself has the keyboard. Return and
 * Escape are nothing here. */
static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	AiGuiInteractionDock *self = user_data;
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
	GtkWidget *focus = root != NULL ? gtk_root_get_focus(root) : NULL;
	AiInteractionChoice choice;

	if (self->current == NULL || focus == NULL || GTK_IS_EDITABLE(focus) || GTK_IS_TEXT(focus) ||
	    (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) != 0)
		return GDK_EVENT_PROPAGATE;
	switch (keyval)
	{
		case GDK_KEY_y: choice = AI_INTERACTION_CHOICE_ALLOW_ONCE; break;
		case GDK_KEY_s: choice = AI_INTERACTION_CHOICE_ALLOW_SESSION; break;
		case GDK_KEY_a: choice = AI_INTERACTION_CHOICE_ALLOW_ALWAYS; break;
		case GDK_KEY_n: choice = AI_INTERACTION_CHOICE_DENY; break;
		case GDK_KEY_r: choice = AI_INTERACTION_CHOICE_DENY_FEEDBACK; break;
		default: return GDK_EVENT_PROPAGATE;
	}
	if (!ai_interaction_has_option(self->current, choice))
		return GDK_EVENT_STOP;
	if (choice == AI_INTERACTION_CHOICE_DENY)
	{
		dock_deny(self, NULL);
	}
	else if (choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
	{
		gtk_widget_set_visible(self->words_row, TRUE);
		gtk_widget_grab_focus(self->words);
	}
	else
	{
		dock_allow(self, choice);
	}
	return GDK_EVENT_STOP;
}

/* ================================================================
 * GObject
 * ================================================================ */

const gchar *
ai_gui_interaction_css(void)
{
	return
	".ai-ask { background-color: @card_bg_color; color: @card_fg_color; border: 1px solid alpha(@accent_bg_color, 0.45);"
	" border-radius: 16px; padding: 12px 14px; margin-bottom: 8px; box-shadow: 0 2px 10px alpha(black, 0.12); }\n"
	".ai-ask:focus { outline: 2px solid alpha(@accent_bg_color, 0.6); outline-offset: -2px; }\n"
	".ai-ask-icon { color: @accent_color; }\n"
	".ai-ask-command, .ai-ask-diff { background-color: mix(@card_bg_color, @card_fg_color, 0.06); border-radius: 10px; }\n"
	".ai-ask-command label { padding: 8px 12px; }\n"
	".ai-ask-diff label { padding: 6px 12px; }\n"
	".ai-ask-plan { border-radius: 10px; }\n"
	".ai-ask-target { color: @accent_color; font-size: round(0.94em, 1px); }\n"
	".ai-ask-question { font-weight: bold; }\n"
	".ai-ask-choice { padding: 3px 4px; }\n"
	".ai-answer { border-radius: 999px; padding: 4px 16px; min-height: 26px; font-size: 0.94em; font-weight: normal; }\n"
	".ai-ask-lasting { color: alpha(@card_fg_color, 0.75); font-size: 0.92em; }\n"
	".ai-ask-rule { border: 1px solid alpha(@card_fg_color, 0.18); border-radius: 10px; }\n"
	".ai-ask-rule label { padding: 6px 12px; }\n";
}

static void
ai_gui_interaction_dock_dispose(GObject *object)
{
	AiGuiInteractionDock *self = AI_GUI_INTERACTION_DOCK(object);

	if (self->tick_id != 0)
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->tick_id);
	self->tick_id = 0;
	if (self->waiting != NULL)
		g_clear_signal_handler(&self->waiting_id, self->waiting);
	g_clear_object(&self->waiting);
	g_clear_weak_pointer(&self->owner);
	g_clear_object(&self->current);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_pointer(&self->fields, g_ptr_array_unref);
	G_OBJECT_CLASS(ai_gui_interaction_dock_parent_class)->dispose(object);
}

static void
ai_gui_interaction_dock_class_init(AiGuiInteractionDockClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_interaction_dock_dispose;
	gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(widget_class, "aidock");
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_SHOW_OWNER] = g_signal_new("show-owner", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_OBJECT);
}

static void
ai_gui_interaction_dock_init(AiGuiInteractionDock *self)
{
	GtkEventController *keys = gtk_event_controller_key_new();

	self->fields = g_ptr_array_new_with_free_func(field_free);
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
	gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), self);
	gtk_widget_add_controller(GTK_WIDGET(self), keys);
}

GtkWidget *
ai_gui_interaction_dock_new(AiGuiWaiting *waiting)
{
	AiGuiInteractionDock *self = g_object_new(AI_GUI_TYPE_INTERACTION_DOCK, NULL);

	g_return_val_if_fail(AI_GUI_IS_WAITING(waiting), GTK_WIDGET(self));
	self->waiting = g_object_ref(waiting);
	self->waiting_id = g_signal_connect_swapped(waiting, "changed", G_CALLBACK(dock_sync), self);
	dock_sync(self);
	return GTK_WIDGET(self);
}
