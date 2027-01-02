/*
 * ai-gui-registry.c - An agent from the public list, after seeing its command
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The Agent Client Protocol has a registry of programs that speak it.  It
 * is somebody else's file: what it says about a program is shown as it is,
 * and only the command that was on screen when the person said yes is kept.
 */

#include <string.h>

#include "ai-gui-i18n.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panel.h"
#include "ai-gui-registry.h"

typedef struct
{
	AiGuiWindow         *window;       /* borrowed: the dialog is on it */
	AdwPreferencesGroup *chosen;       /* on the page */
	GPtrArray           *chosen_rows;
	AdwDialog           *dialog;       /* the list, while it is open; weak */
	AdwPreferencesGroup *found;
	GtkWidget           *stack;
	GtkWidget           *failure;
	GtkWidget           *search;
	GPtrArray           *found_rows;
	GCancellable        *cancellable;
} Registry;

static void fill_chosen(Registry *self);

static void
registry_free(gpointer data)
{
	Registry *self = data;

	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	g_clear_weak_pointer(&self->dialog);
	g_ptr_array_unref(self->chosen_rows);
	g_ptr_array_unref(self->found_rows);
	g_free(self);
}

/* "VARIABLE=value program 'a word' ...", as one would type it. */
static gchar *
command_of(const AiAcpPreset *preset)
{
	const gchar * const *argv = ai_acp_preset_get_argv(preset);
	const gchar * const *env = ai_acp_preset_get_environment(preset);
	g_autoptr(GString) line = g_string_new(NULL);
	guint i;

	for (i = 0; env != NULL && env[i] != NULL; i++)
	{
		const gchar *value = strchr(env[i], '=');
		g_autofree gchar *quoted = g_shell_quote(value != NULL ? value + 1 : "");

		g_string_append_printf(line, "%.*s=%s ", (gint)(value != NULL ? value - env[i] : (gssize)strlen(env[i])), env[i], quoted);
	}
	for (i = 0; argv[i] != NULL; i++)
	{
		gboolean plain = argv[i][0] != '\0' && strspn(argv[i],
			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./@:=+,%") == strlen(argv[i]);
		g_autofree gchar *quoted = plain ? g_strdup(argv[i]) : g_shell_quote(argv[i]);

		g_string_append_printf(line, "%s%s", i > 0 ? " " : "", quoted);
	}
	/* every character that would hide something spelled out */
	return ai_gui_plain_text(line->str);
}

static GtkWidget *
text_row(const gchar *title, const gchar *text, gboolean command)
{
	GtkWidget *row = adw_action_row_new();
	g_autofree gchar *plain = ai_gui_plain_text(text);

	g_object_set(row, "use-markup", FALSE, NULL);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), plain);
	adw_action_row_set_subtitle_selectable(ADW_ACTION_ROW(row), TRUE);
	adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
	gtk_widget_add_css_class(row, "property");
	if (command)
		gtk_widget_add_css_class(row, "monospace");
	return row;
}

static GtkWidget *
icon_button(const gchar *icon, const gchar *words)
{
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, words);
	return button;
}

/* ================================================================
 * Keeping one, and letting it go
 * ================================================================ */

typedef struct
{
	AiAcpPreset *keep;
	gchar       *forget;
} Change;

static void
change_free(gpointer data)
{
	Change *change = data;

	g_clear_pointer(&change->keep, ai_acp_preset_unref);
	g_free(change->forget);
	g_free(change);
}

static void
change_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Change *change = data;
	GError *error = NULL;
	gboolean ok = change->keep != NULL ? ai_acp_presets_keep(change->keep, &error) : ai_acp_presets_forget(change->forget, &error);

	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_changed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Registry *self = user_data;
	g_autoptr(GError) error = NULL;
	Change *change = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		ai_gui_window_toast(self->window, "%s", error->message);
	}
	else if (change->keep != NULL)
	{
		if (self->dialog != NULL)
			adw_dialog_close(self->dialog);
		ai_gui_window_toast(self->window, _("%s can be chosen as a provider now"), ai_acp_preset_get_name(change->keep));
	}
	fill_chosen(self);
}

static void
change(Registry *self, AiAcpPreset *keep, const gchar *forget)
{
	Change *job = g_new0(Change, 1);
	g_autoptr(GTask) task = g_task_new(NULL, self->cancellable, on_changed, self);

	job->keep = keep != NULL ? ai_acp_preset_ref(keep) : NULL;
	job->forget = g_strdup(forget);
	g_task_set_task_data(task, job, change_free);
	g_task_run_in_thread(task, change_thread);
}

static void
on_agreed(AdwAlertDialog *dialog, const gchar *response, gpointer user_data)
{
	if (g_str_equal(response, "add"))
		change(user_data, g_object_get_data(G_OBJECT(dialog), "ai-preset"), NULL);
}

static void
on_add(GtkButton *button, gpointer user_data)
{
	Registry *self = user_data;
	AiAcpPreset *preset = g_object_get_data(G_OBJECT(button), "ai-preset");
	g_autofree gchar *name = ai_gui_plain_line(ai_acp_preset_get_name(preset));
	g_autofree gchar *title = g_strdup_printf(_("Add %s?"), name);
	g_autofree gchar *command = command_of(preset);
	AdwDialog *dialog = adw_alert_dialog_new(title,
		_("A conversation with it runs exactly this, in the project's folder and with your rights:"));
	GtkWidget *label = gtk_label_new(command);

	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	/* the pointer can mark it; the keyboard begins at Cancel */
	gtk_widget_set_focusable(label, FALSE);
	gtk_widget_add_css_class(label, "ai-monospace");
	gtk_widget_add_css_class(label, "card");
	gtk_widget_add_css_class(label, "ai-registry-command");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", _("Cancel"), "add", _("Add it"), NULL);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "ai-preset", ai_acp_preset_ref(preset), (GDestroyNotify)ai_acp_preset_unref);
	g_signal_connect(dialog, "response", G_CALLBACK(on_agreed), self);
	adw_dialog_present(dialog, GTK_WIDGET(self->dialog));
}

static void
on_forget(GtkButton *button, gpointer user_data)
{
	change(user_data, NULL, g_object_get_data(G_OBJECT(button), "ai-id"));
}

static void
on_use(GtkButton *button, gpointer user_data)
{
	Registry *self = user_data;
	g_autofree gchar *line = g_strdup_printf("switch-provider %s", (const gchar *)g_object_get_data(G_OBJECT(button), "ai-id"));

	ai_actions_run(ai_gui_window_get_actions(self->window), line);
}

/* ================================================================
 * The list
 * ================================================================ */

static void
on_copy(GtkButton *button, gpointer user_data)
{
	Registry *self = user_data;

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), g_object_get_data(G_OBJECT(button), "ai-text"));
	ai_gui_window_toast(self->window, "%s", _("Copied. Look at it before you run it."));
}

static GtkWidget *
agent_row(Registry *self, AiAcpPreset *preset)
{
	GtkWidget *row = adw_expander_row_new();
	g_autofree gchar *name = ai_gui_plain_line(ai_acp_preset_get_name(preset));
	g_autofree gchar *about = ai_acp_preset_get_description(preset) != NULL ? ai_gui_plain_line(ai_acp_preset_get_description(preset)) : NULL;
	g_autofree gchar *command = command_of(preset);
	g_autoptr(AiAcpPreset) known = ai_acp_presets_lookup(ai_acp_preset_get_id(preset));
	GtkWidget *button;
	GtkWidget *child;

	g_object_set(row, "use-markup", FALSE, NULL);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
	adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(row), about != NULL ? about : "");
	adw_expander_row_set_subtitle_lines(ADW_EXPANDER_ROW(row), 2);
	adw_expander_row_add_row(ADW_EXPANDER_ROW(row), text_row(_("It would run"), command, TRUE));
	if (ai_acp_preset_get_install_hint(preset) != NULL)
	{
		child = text_row(_("It is not installed from here. That would be"), ai_acp_preset_get_install_hint(preset), TRUE);
		button = icon_button("edit-copy-symbolic", _("Copy this"));
		g_object_set_data_full(G_OBJECT(button), "ai-text", g_strdup(ai_acp_preset_get_install_hint(preset)), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_copy), self);
		adw_action_row_add_suffix(ADW_ACTION_ROW(child), button);
		adw_expander_row_add_row(ADW_EXPANDER_ROW(row), child);
	}
	if (ai_acp_preset_get_version(preset) != NULL || ai_acp_preset_get_license(preset) != NULL)
	{
		g_autofree gchar *facts = g_strdup_printf("%s%s%s",
			ai_acp_preset_get_version(preset) != NULL ? ai_acp_preset_get_version(preset) : "",
			ai_acp_preset_get_version(preset) != NULL && ai_acp_preset_get_license(preset) != NULL ? " \xc2\xb7 " : "",
			ai_acp_preset_get_license(preset) != NULL ? ai_acp_preset_get_license(preset) : "");

		adw_expander_row_add_row(ADW_EXPANDER_ROW(row), text_row(_("Version and licence, as the list has them"), facts, FALSE));
	}
	if (ai_acp_preset_get_docs_url(preset) != NULL)
		adw_expander_row_add_row(ADW_EXPANDER_ROW(row), text_row(_("More about it"), ai_acp_preset_get_docs_url(preset), FALSE));
	child = adw_action_row_new();
	button = gtk_button_new_with_label(known != NULL ? _("It is here already") : _("Add…"));
	gtk_widget_set_sensitive(button, known == NULL);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_object_set_data_full(G_OBJECT(button), "ai-preset", ai_acp_preset_ref(preset), (GDestroyNotify)ai_acp_preset_unref);
	g_signal_connect(button, "clicked", G_CALLBACK(on_add), self);
	adw_action_row_add_suffix(ADW_ACTION_ROW(child), button);
	adw_expander_row_add_row(ADW_EXPANDER_ROW(row), child);
	g_object_set_data_full(G_OBJECT(row), "ai-words", g_strdup_printf("%s\n%s\n%s", name, about != NULL ? about : "",
		ai_acp_preset_get_id(preset)), g_free);
	return row;
}

static void
on_fetched(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Registry *self = user_data;
	g_autoptr(GError) error = NULL;
	GList *presets = ai_acp_registry_fetch_finish(result, &error);
	GList *item;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || self->dialog == NULL)
	{
		g_list_free_full(presets, (GDestroyNotify)ai_acp_preset_unref);
		return;
	}
	if (presets == NULL)
	{
		g_autofree gchar *escaped = g_markup_escape_text(error != NULL ? error->message : _("It has nothing for this machine."), -1);

		adw_status_page_set_description(ADW_STATUS_PAGE(self->failure), escaped);
		gtk_stack_set_visible_child(GTK_STACK(self->stack), self->failure);
		return;
	}
	for (item = presets; item != NULL; item = item->next)
	{
		GtkWidget *row = agent_row(self, item->data);

		adw_preferences_group_add(self->found, row);
		g_ptr_array_add(self->found_rows, row);
	}
	g_list_free_full(presets, (GDestroyNotify)ai_acp_preset_unref);
	gtk_widget_set_visible(self->search, TRUE);
	gtk_stack_set_visible_child_name(GTK_STACK(self->stack), "list");
	gtk_widget_grab_focus(self->search);
}

static void
on_search(GtkSearchEntry *entry, gpointer user_data)
{
	Registry *self = user_data;
	g_autofree gchar *needle = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(entry)), -1);
	guint i;

	for (i = 0; i < self->found_rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(self->found_rows, i);
		g_autofree gchar *words = g_utf8_casefold(g_object_get_data(G_OBJECT(row), "ai-words"), -1);

		gtk_widget_set_visible(row, strstr(words, needle) != NULL);
	}
}

static void
on_list_closed(AdwDialog *dialog, gpointer user_data)
{
	Registry *self = user_data;

	g_ptr_array_set_size(self->found_rows, 0);
	g_clear_weak_pointer(&self->dialog);
}

static void
on_show_list(AdwButtonRow *row, gpointer user_data)
{
	Registry *self = user_data;
	GtkWidget *view = adw_toolbar_view_new();
	GtkWidget *page = adw_preferences_page_new();
	GtkWidget *waiting = adw_status_page_new();
	GtkWidget *spinner = adw_spinner_new();
	AdwDialog *dialog = adw_dialog_new();

	adw_dialog_set_title(dialog, _("Agents of the ACP registry"));
	adw_dialog_set_content_width(dialog, 620);
	adw_dialog_set_content_height(dialog, 600);
	self->found = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_description(self->found,
		_("Whoever makes an agent writes its entry. ai-glib has tried none of them. Look at what it would run before you add it."));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), self->found);
	gtk_widget_set_size_request(spinner, 32, 32);
	gtk_widget_set_halign(spinner, GTK_ALIGN_CENTER);
	adw_status_page_set_child(ADW_STATUS_PAGE(waiting), spinner);
	adw_status_page_set_description(ADW_STATUS_PAGE(waiting), _("Asking for the list…"));
	self->failure = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(self->failure), "dialog-warning-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(self->failure), _("There is no list"));
	self->stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(self->stack), waiting, "waiting");
	gtk_stack_add_named(GTK_STACK(self->stack), self->failure, "failure");
	gtk_stack_add_named(GTK_STACK(self->stack), page, "list");
	self->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(self->search), _("Find an agent"));
	gtk_widget_set_margin_start(self->search, 12);
	gtk_widget_set_margin_end(self->search, 12);
	gtk_widget_set_visible(self->search, FALSE);
	g_signal_connect(self->search, "search-changed", G_CALLBACK(on_search), self);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), adw_header_bar_new());
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), self->search);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), self->stack);
	adw_dialog_set_child(dialog, view);
	g_signal_connect(dialog, "closed", G_CALLBACK(on_list_closed), self);
	g_set_weak_pointer(&self->dialog, dialog);
	adw_dialog_present(dialog, GTK_WIDGET(self->window));
	ai_acp_registry_fetch_async(NULL, self->cancellable, on_fetched, self);
}

/* ================================================================
 * The page
 * ================================================================ */

static void
fill_chosen(Registry *self)
{
	GList *presets = ai_acp_presets_list();
	GList *item;
	guint i;

	for (i = 0; i < self->chosen_rows->len; i++)
		adw_preferences_group_remove(self->chosen, g_ptr_array_index(self->chosen_rows, i));
	g_ptr_array_set_size(self->chosen_rows, 0);
	for (item = presets; item != NULL; item = item->next)
	{
		const AiAcpPreset *preset = item->data;
		GtkWidget *row;
		GtkWidget *use;
		GtkWidget *forget;
		g_autofree gchar *name = NULL;
		g_autofree gchar *command = NULL;

		if (ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_BUILTIN)
			continue;
		name = ai_gui_plain_line(ai_acp_preset_get_name(preset));
		command = command_of(preset);
		row = text_row(name, command, TRUE);
		gtk_widget_remove_css_class(row, "property");
		use = gtk_button_new_with_label(_("Use here"));
		gtk_widget_set_valign(use, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(use, _("The conversation on screen goes on with it"));
		forget = icon_button("user-trash-symbolic", _("Take it off this list. What is installed stays."));
		g_object_set_data_full(G_OBJECT(use), "ai-id", g_strdup(ai_acp_preset_get_id(preset)), g_free);
		g_object_set_data_full(G_OBJECT(forget), "ai-id", g_strdup(ai_acp_preset_get_id(preset)), g_free);
		g_signal_connect(use, "clicked", G_CALLBACK(on_use), self);
		g_signal_connect(forget, "clicked", G_CALLBACK(on_forget), self);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), use);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), forget);
		adw_preferences_group_add(self->chosen, row);
		g_ptr_array_add(self->chosen_rows, row);
	}
	g_list_free_full(presets, (GDestroyNotify)ai_acp_preset_unref);
}

void
ai_gui_registry_add_group(AdwPreferencesPage *page, AiGuiWindow *window)
{
	Registry *self = g_new0(Registry, 1);
	GtkWidget *show = adw_button_row_new();
	const gchar *where = g_getenv("AI_ACP_REGISTRY") != NULL ? g_getenv("AI_ACP_REGISTRY") : AI_ACP_REGISTRY_URL;
	g_autofree gchar *about = g_strdup_printf(
		_("Programs that speak the Agent Client Protocol. The list is asked for at %s when you press the button, and not before."), where);
	g_autofree gchar *escaped = g_markup_escape_text(about, -1);

	self->window = window;
	self->cancellable = g_cancellable_new();
	self->chosen_rows = g_ptr_array_new();
	self->found_rows = g_ptr_array_new();
	self->chosen = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
	adw_preferences_group_set_title(self->chosen, _("More agents"));
	adw_preferences_group_set_description(self->chosen, escaped);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(show), _("Show the list…"));
	g_signal_connect(show, "activated", G_CALLBACK(on_show_list), self);
	adw_preferences_group_add(self->chosen, show);
	adw_preferences_page_add(page, self->chosen);
	fill_chosen(self);
	/* as long as the page */
	g_object_set_data_full(G_OBJECT(page), "ai-registry", self, registry_free);
}
