/*
 * ai-gui-prefs.c - Every setting there is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two kinds of setting, and each page says which it has: those of ai-glib
 * in config.yaml, which ai and ai-tui read as well, and those of this
 * window in settings.json. The first are written by the hub on a worker,
 * one key at a time and nothing else in the file touched; what the file
 * says afterwards is what is shown.
 */

#include <string.h>

#include "core/ai-theme.h"

#include "ai-gui-hooks.h"
#include "ai-gui-hub.h"
#include "ai-gui-i18n.h"
#include "ai-gui-keys.h"
#include "ai-gui-panel.h"
#include "ai-gui-prefs.h"
#include "ai-gui-registry.h"
#include "ai-gui-style.h"
#include "ai-gui-voice.h"

/* A pause this long ends a sequence that is being typed for a binding. */
#define PREFS_SEQUENCE_PAUSE_MS (1400)

typedef struct
{
	AiGuiWindow  *window;
	AiGuiHub     *hub;
	AiGuiSession *session;       /* the one on screen, or NULL */
	AdwDialog    *dialog;
	GCancellable *cancellable;
	GtkWidget    *split;
	GtkWidget    *list;
	GtkWidget    *stack;
	GtkWidget    *content_title;
	gboolean      filling;       /* rows are set by us */

	AdwPreferencesGroup *health_group;
	GPtrArray           *health_rows;
	AdwPreferencesGroup *approvals_group;
	GPtrArray           *approval_rows;

	/* a binding being typed */
	GtkWidget *capture_row;
	GtkWidget *capture_label;
	gchar     *capture_action;
	GString   *capture_keys;
	GSource   *capture_timer;
} Prefs;

static void
prefs_free(gpointer data, GClosure *closure)
{
	Prefs *prefs = data;

	g_cancellable_cancel(prefs->cancellable);
	if (prefs->capture_timer != NULL)
	{
		g_source_destroy(prefs->capture_timer);
		g_source_unref(prefs->capture_timer);
	}
	g_signal_handlers_disconnect_by_data(ai_gui_hub_get_health(prefs->hub), prefs);
	g_signal_handlers_disconnect_by_data(ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window)), prefs);
	g_ptr_array_unref(prefs->health_rows);
	g_ptr_array_unref(prefs->approval_rows);
	if (prefs->capture_keys != NULL)
		g_string_free(prefs->capture_keys, TRUE);
	g_free(prefs->capture_action);
	g_clear_object(&prefs->cancellable);
	g_clear_object(&prefs->session);
	g_clear_object(&prefs->hub);
	g_clear_object(&prefs->window);
	g_free(prefs);
}

/* ================================================================
 * Saving
 * ================================================================ */

static void
on_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(GError) error = NULL;

	/* as it is: it names the key, the file and why */
	if (!ai_gui_hub_save_settings_finish(AI_GUI_HUB(source), result, &error))
		ai_gui_window_toast(window, "%s", error->message);
}

static void
save(Prefs *prefs, gboolean shared, const gchar *name, const gchar *value)
{
	g_autofree gchar *setting = NULL;
	const gchar *settings[] = { NULL, NULL };

	if (prefs->filling)
		return;
	setting = g_strdup_printf("%s=%s", name, value != NULL ? value : "");
	settings[0] = setting;
	ai_gui_hub_save_settings_async(prefs->hub, shared, settings, on_saved, g_object_ref(prefs->window));
}

static void
save_list(Prefs *prefs, gboolean shared, const gchar *name, const gchar * const *items)
{
	ai_gui_hub_save_setting_list_async(prefs->hub, shared, name, items, on_saved, g_object_ref(prefs->window));
}

static void
own_changed(Prefs *prefs)
{
	ai_gui_style_apply_settings(ai_gui_hub_get_settings(prefs->hub));
	ai_gui_hub_settings_changed(prefs->hub);
}

/* ================================================================
 * Rows
 * ================================================================ */

/* Text of a row is markup unless it is told not to be. */
static void
row_text(GtkWidget *row, const gchar *title, const gchar *subtitle)
{
	g_object_set(row, "use-markup", FALSE, NULL);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	if (subtitle != NULL && ADW_IS_ACTION_ROW(row))
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
}

static AdwPreferencesGroup *
add_group(GtkWidget *page, const gchar *title, const gchar *description)
{
	AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());

	if (title != NULL)
		adw_preferences_group_set_title(group, title);
	if (description != NULL)
		adw_preferences_group_set_description(group, description);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), group);
	return group;
}

static void
on_config_switch(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	save(user_data, GPOINTER_TO_INT(g_object_get_data(row, "ai-shared")), g_object_get_data(row, "ai-setting"),
		adw_switch_row_get_active(ADW_SWITCH_ROW(row)) ? "true" : "false");
}

static void
config_switch(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, const gchar *setting, gboolean shared, gboolean value)
{
	GtkWidget *row = adw_switch_row_new();

	row_text(row, title, subtitle);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), value);
	g_object_set_data(G_OBJECT(row), "ai-setting", (gpointer)setting);
	g_object_set_data(G_OBJECT(row), "ai-shared", GINT_TO_POINTER(shared));
	g_signal_connect(row, "notify::active", G_CALLBACK(on_config_switch), prefs);
	adw_preferences_group_add(group, row);
}

static void
on_config_combo(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	gchar **values = g_object_get_data(row, "ai-values");
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at != GTK_INVALID_LIST_POSITION)
		save(user_data, GPOINTER_TO_INT(g_object_get_data(row, "ai-shared")), g_object_get_data(row, "ai-setting"),
			values[at]);
}

static GtkWidget *
combo_row(AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, const gchar * const *labels, const gchar * const *values, const gchar *value)
{
	GtkWidget *row = adw_combo_row_new();
	g_autoptr(GtkStringList) model = gtk_string_list_new(labels);
	guint i;

	row_text(row, title, subtitle);
	adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(model));
	if (g_strv_length((gchar **)labels) > 8)
	{
		GtkExpression *name = gtk_property_expression_new(GTK_TYPE_STRING_OBJECT, NULL, "string");

		adw_combo_row_set_expression(ADW_COMBO_ROW(row), name);
		adw_combo_row_set_enable_search(ADW_COMBO_ROW(row), TRUE);
		gtk_expression_unref(name);
	}
	for (i = 0; values[i] != NULL; i++)
		if (g_strcmp0(values[i], value != NULL ? value : "") == 0)
			adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
	g_object_set_data_full(G_OBJECT(row), "ai-values", g_strdupv((gchar **)values), (GDestroyNotify)g_strfreev);
	adw_preferences_group_add(group, row);
	return row;
}

static void
config_combo(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, const gchar *setting, gboolean shared, const gchar * const *labels, const gchar * const *values, const gchar *value)
{
	GtkWidget *row = combo_row(group, title, subtitle, labels, values, value);

	g_object_set_data(G_OBJECT(row), "ai-setting", (gpointer)setting);
	g_object_set_data(G_OBJECT(row), "ai-shared", GINT_TO_POINTER(shared));
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_config_combo), prefs);
}

static void
on_config_entry(AdwEntryRow *row, gpointer user_data)
{
	save(user_data, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "ai-shared")),
		g_object_get_data(G_OBJECT(row), "ai-setting"), gtk_editable_get_text(GTK_EDITABLE(row)));
}

static GtkWidget *
entry_row(AdwPreferencesGroup *group, const gchar *title, const gchar *value)
{
	GtkWidget *row = adw_entry_row_new();

	row_text(row, title, NULL);
	gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
	adw_preferences_group_add(group, row);
	return row;
}

static void
config_entry(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, const gchar *setting, gboolean shared, const gchar *value)
{
	GtkWidget *row = entry_row(group, title, value);

	g_object_set_data(G_OBJECT(row), "ai-setting", (gpointer)setting);
	g_object_set_data(G_OBJECT(row), "ai-shared", GINT_TO_POINTER(shared));
	g_signal_connect(row, "apply", G_CALLBACK(on_config_entry), prefs);
}

static void
on_config_spin(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	g_autofree gchar *value = g_strdup_printf("%d", (gint)adw_spin_row_get_value(ADW_SPIN_ROW(row)));

	save(user_data, GPOINTER_TO_INT(g_object_get_data(row, "ai-shared")), g_object_get_data(row, "ai-setting"), value);
}

static GtkWidget *
spin_row(AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, gint least, gint most, gint step, gint value)
{
	GtkWidget *row = adw_spin_row_new_with_range(least, most, step);

	row_text(row, title, subtitle);
	adw_spin_row_set_value(ADW_SPIN_ROW(row), value);
	adw_preferences_group_add(group, row);
	return row;
}

static void
config_spin(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, const gchar *setting, gboolean shared, gint least, gint most, gint step, gint value)
{
	GtkWidget *row = spin_row(group, title, subtitle, least, most, step, value);

	g_object_set_data(G_OBJECT(row), "ai-setting", (gpointer)setting);
	g_object_set_data(G_OBJECT(row), "ai-shared", GINT_TO_POINTER(shared));
	g_signal_connect(row, "notify::value", G_CALLBACK(on_config_spin), prefs);
}

static GtkWidget *
switch_row(AdwPreferencesGroup *group, const gchar *title, const gchar *subtitle, gboolean value)
{
	GtkWidget *row = adw_switch_row_new();

	row_text(row, title, subtitle);
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), value);
	adw_preferences_group_add(group, row);
	return row;
}

static GtkWidget *
new_page(void)
{
	return adw_preferences_page_new();
}

static void
on_own_switch(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	gboolean *member = g_object_get_data(row, "ai-member");

	*member = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
	own_changed(user_data);
}

static void
on_own_spin(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	gint *member = g_object_get_data(row, "ai-member");

	*member = (gint)adw_spin_row_get_value(ADW_SPIN_ROW(row));
	own_changed(user_data);
}

static void
on_own_combo(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	gchar **values = g_object_get_data(row, "ai-values");
	gchar **member = g_object_get_data(row, "ai-member");
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at == GTK_INVALID_LIST_POSITION)
		return;
	g_set_str(member, values[at]);
	own_changed(user_data);
}

static void
own_row(Prefs *prefs, GtkWidget *row, const gchar *signal, GCallback callback, gpointer member)
{
	g_object_set_data(G_OBJECT(row), "ai-member", member);
	g_signal_connect(row, signal, callback, prefs);
}

/* ---- a microphone or a loudspeaker, by its name ---- */

static void
on_device(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	gchar **values = g_object_get_data(row, "ai-values");
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at == GTK_INVALID_LIST_POSITION || g_object_get_data(row, "ai-filling") != NULL)
		return;
	g_set_str((gchar **)g_object_get_data(row, "ai-member"), *values[at] != '\0' ? values[at] : NULL);
	own_changed(user_data);
}

/* @found has those that are there; the chosen one stays in the list while
 * it is not, a headset in a drawer for example. */
static void
device_row_fill(GObject *row, GPtrArray *found)
{
	gchar * const *member = g_object_get_data(row, "ai-member");
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GtkStringList) model = NULL;
	guint chosen = 0;
	guint i;

	g_ptr_array_add(names, g_strdup(_("The desktop's own choice")));
	g_ptr_array_add(values, g_strdup(""));
	for (i = 0; found != NULL && i < found->len; i++)
	{
		const AiGuiAudioDevice *device = g_ptr_array_index(found, i);

		if (g_strcmp0(device->description, *member) == 0)
			chosen = values->len;
		g_ptr_array_add(names, g_strdup(device->name));
		g_ptr_array_add(values, g_strdup(device->description));
	}
	if (*member != NULL && **member != '\0' && chosen == 0)
	{
		const gchar *quote = strchr(*member, '"');

		/* what the desktop called it is not known while it is away */
		chosen = values->len;
		g_ptr_array_add(names, g_strdup_printf(found != NULL ? _("%.*s (not connected)") : "%.*s",
			quote != NULL ? (gint)strcspn(quote + 1, "\"") : (gint)strlen(*member), quote != NULL ? quote + 1 : *member));
		g_ptr_array_add(values, g_strdup(*member));
	}
	g_ptr_array_add(names, NULL);
	g_ptr_array_add(values, NULL);
	g_object_set_data(row, "ai-filling", GINT_TO_POINTER(1));
	model = gtk_string_list_new((const gchar * const *)names->pdata);
	g_object_set_data_full(row, "ai-values", g_strdupv((gchar **)values->pdata), (GDestroyNotify)g_strfreev);
	adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(model));
	adw_combo_row_set_selected(ADW_COMBO_ROW(row), chosen);
	g_object_set_data(row, "ai-filling", NULL);
}

static void
on_devices(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GObject) row = user_data;
	g_autoptr(GPtrArray) found = ai_gui_voice_list_devices_finish(result, NULL);

	/* NULL: the dialog was closed meanwhile */
	if (found != NULL)
		device_row_fill(row, found);
}

static void
device_row(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, gboolean output, gchar **member)
{
	GtkWidget *row = adw_combo_row_new();

	row_text(row, title, NULL);
	g_object_set_data(G_OBJECT(row), "ai-member", member);
	device_row_fill(G_OBJECT(row), NULL);
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_device), prefs);
	adw_preferences_group_add(group, row);
	ai_gui_voice_list_devices_async(output, prefs->cancellable, on_devices, g_object_ref(row));
}

/* ================================================================
 * General
 * ================================================================ */

static void
on_max_tokens(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	gint value = (gint)adw_spin_row_get_value(ADW_SPIN_ROW(row));

	ai_conversation_set_max_tokens(ai_gui_session_get_conversation(prefs->session), value);
	ai_gui_session_get_options(prefs->session)->max_tokens = value;
}

static void
on_compact_at(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	g_autofree gchar *value = g_strdup_printf("%d.%02d", (gint)adw_spin_row_get_value(ADW_SPIN_ROW(row)) / 100,
		(gint)adw_spin_row_get_value(ADW_SPIN_ROW(row)) % 100);

	save(user_data, TRUE, "context.compact-at", value);
}

static void
on_stream(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	gboolean on = adw_switch_row_get_active(ADW_SWITCH_ROW(row));

	ai_conversation_set_stream(ai_gui_session_get_conversation(prefs->session), on);
	ai_gui_session_get_options(prefs->session)->stream = on;
}

static void
on_local_tools(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	AiConversation *conversation = ai_gui_session_get_conversation(prefs->session);

	ai_conversation_set_local_tools(conversation, adw_switch_row_get_active(ADW_SWITCH_ROW(row)));
	/* It is refused for a wrapped CLI, which runs its own: what came of it
	 * is shown, not what was asked for. */
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), ai_conversation_get_local_tools(conversation));
	ai_gui_session_get_options(prefs->session)->local_tools = ai_conversation_get_local_tools(conversation);
}

static void
on_system(AdwEntryRow *row, gpointer user_data)
{
	Prefs *prefs = user_data;

	ai_gui_session_set_system(prefs->session, gtk_editable_get_text(GTK_EDITABLE(row)));
}

static GtkWidget *
build_general(Prefs *prefs)
{
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("New conversations"),
		_("In config.yaml, for ai-gui. --provider and --model on the command line win."));
	GList *names = ai_provider_factory_list_names();
	g_autoptr(GPtrArray) labels = g_ptr_array_new();
	g_autoptr(GPtrArray) values = g_ptr_array_new();
	g_autofree gchar *provider = ai_config_dup_app_provider_name(config, "ai-gui");
	gboolean updates = FALSE;
	GList *iter;

	g_object_get(config, "update-check", &updates, NULL);
	for (iter = names; iter != NULL; iter = iter->next)
	{
		g_ptr_array_add(labels, (gpointer)ai_gui_provider_label(iter->data));
		g_ptr_array_add(values, iter->data);
	}
	g_ptr_array_add(labels, NULL);
	g_ptr_array_add(values, NULL);
	config_combo(prefs, group, _("Provider"), NULL, "default_provider", FALSE, (const gchar * const *)labels->pdata,
		(const gchar * const *)values->pdata, provider);
	g_list_free_full(names, g_free);
	config_entry(prefs, group, _("Model (empty for the provider's own)"), "default_model", FALSE,
		ai_config_get_app_model(config, "ai-gui"));
	config_switch(prefs, group, _("Start on the dashboard"),
		_("With nothing on the command line that says which conversation is wanted"), "open-dashboard-on-load", FALSE,
		ai_config_get_app_dashboard(config, "ai-gui"));

	group = add_group(page, _("Updates"), _("In config.yaml, for every ai-glib program."));
	config_switch(prefs, group, _("Look for updates"), _("In the background; off until it is turned on"),
		"updates.check", TRUE, updates);

	{
		AiGuiSettings *settings = ai_gui_hub_get_settings(prefs->hub);
		const gchar *busy_labels[] = { _("Waits"), _("Goes into it"), _("Stops it"), NULL };
		static const gchar *busy_values[] = { "queue", "steer", "interrupt", NULL };

		group = add_group(page, _("The message box"), NULL);
		config_combo(prefs, group, _("What is sent during a turn"),
			_("With Enter; Alt+Enter does the other thing. Where the provider takes no words in the middle of a turn, they wait."),
			"ui.while-busy", FALSE, busy_labels, busy_values, ai_config_get_while_busy(config, "ai-gui"));
		device_row(prefs, group, _("Microphone"), FALSE, &settings->voice_input);
		device_row(prefs, group, _("Loudspeaker"), TRUE, &settings->voice_output);
	}

	{
		gdouble compact_at = ai_config_get_compact_at(config);
		GtkWidget *row;

		group = add_group(page, _("Long conversations"),
			_("In config.yaml, for every ai-glib program. A compaction puts a summary in place of the older turns; it is a request, and is undone with \"compact undo\" until the next turn."));
		row = spin_row(group, _("Compact before a turn when it is this full"), _("Percent of the context window; 0 is never"),
			0, 100, 5, (gint)(compact_at * 100.0 + 0.5));
		g_signal_connect(row, "notify::value", G_CALLBACK(on_compact_at), prefs);
		config_switch(prefs, group, _("Compact one nobody goes on with"), _("Before the provider's prompt cache expires, which makes the next turn dearer"),
			"context.compact-idle", TRUE, ai_config_get_compact_idle(config));

		group = add_group(page, _("Checkpoints"),
			_("The files as they were before and after every turn, in each git repository. In config.yaml, for every ai-glib program."));
		config_spin(prefs, group, _("Keep at most"), _("For each conversation; 0 keeps all"), "checkpoints.keep", TRUE, 0, 1000000, 10,
			(gint)ai_config_get_checkpoints_keep(config));
		config_spin(prefs, group, _("For so many days"), _("0 keeps them for ever. The newest always stays, and what undoes the last restore."),
			"checkpoints.keep-days", TRUE, 0, 36500, 1, (gint)ai_config_get_checkpoints_keep_days(config));
	}

	if (prefs->session != NULL)
	{
		AiConversation *conversation = ai_gui_session_get_conversation(prefs->session);
		GtkWidget *row;

		group = add_group(page, _("This conversation"), ai_gui_session_get_title(prefs->session));
		row = spin_row(group, _("Most tokens in an answer"), NULL, 256, 262144, 256,
			ai_conversation_get_max_tokens(conversation));
		g_signal_connect(row, "notify::value", G_CALLBACK(on_max_tokens), prefs);
		row = switch_row(group, _("Show text as it arrives"), _("Off waits for the whole turn"),
			ai_conversation_get_stream(conversation));
		g_signal_connect(row, "notify::active", G_CALLBACK(on_stream), prefs);
		row = switch_row(group, _("Run tools in this window"), _("For providers over HTTP. A wrapped CLI runs its own."),
			ai_conversation_get_local_tools(conversation));
		g_signal_connect(row, "notify::active", G_CALLBACK(on_local_tools), prefs);
		row = entry_row(group, _("System prompt"), ai_gui_session_get_system(prefs->session));
		g_signal_connect(row, "apply", G_CALLBACK(on_system), prefs);
		row = adw_action_row_new();
		row_text(row, _("Working directory"), ai_gui_session_get_working_directory(prefs->session));
		adw_action_row_set_subtitle_selectable(ADW_ACTION_ROW(row), TRUE);
		adw_preferences_group_add(group, row);
	}
	return page;
}

/* ================================================================
 * Providers
 * ================================================================ */

static void
on_copy(GtkButton *button, gpointer user_data)
{
	Prefs *prefs = user_data;

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), g_object_get_data(G_OBJECT(button), "ai-command"));
	ai_gui_window_toast(prefs->window, "%s", _("Copied. Run it in a terminal, then check again."));
}

static void
fill_health(Prefs *prefs)
{
	static const gchar *icons[] = {
		"content-loading-symbolic", "object-select-symbolic", "dialog-warning-symbolic", "dialog-error-symbolic"
	};
	static const gchar *classes[] = {
		"ai-health-unknown", "ai-health-ok", "ai-health-warning", "ai-health-error"
	};
	GList *answers = ai_provider_health_monitor_list(ai_gui_hub_get_health(prefs->hub));
	GList *iter;
	guint i;

	for (i = 0; i < prefs->health_rows->len; i++)
		adw_preferences_group_remove(prefs->health_group, g_ptr_array_index(prefs->health_rows, i));
	g_ptr_array_set_size(prefs->health_rows, 0);
	for (iter = answers; iter != NULL; iter = iter->next)
	{
		const AiProviderHealth *health = iter->data;
		guint state = MIN((guint)ai_provider_health_get_state(health), 3);
		const gchar *fix = ai_provider_health_get_fix_command(health);
		const gchar *version = ai_provider_health_get_version(health);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *icon = gtk_image_new_from_icon_name(icons[state]);

		row_text(row, ai_provider_health_get_name(health), ai_provider_health_get_message(health));
		gtk_widget_add_css_class(icon, classes[state]);
		adw_action_row_add_prefix(ADW_ACTION_ROW(row), icon);
		if (version != NULL)
		{
			GtkWidget *label = gtk_label_new(version);

			gtk_widget_add_css_class(label, "dim-label");
			gtk_widget_add_css_class(label, "caption");
			gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
			gtk_label_set_max_width_chars(GTK_LABEL(label), 16);
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), label);
		}
		if (fix != NULL)
		{
			GtkWidget *copy = gtk_button_new_from_icon_name("edit-copy-symbolic");
			g_autofree gchar *tip = g_strdup_printf(_("Copy: %s"), fix);

			gtk_widget_add_css_class(copy, "flat");
			gtk_widget_set_valign(copy, GTK_ALIGN_CENTER);
			gtk_widget_set_tooltip_text(copy, tip);
			g_object_set_data_full(G_OBJECT(copy), "ai-command", g_strdup(fix), g_free);
			g_signal_connect(copy, "clicked", G_CALLBACK(on_copy), prefs);
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), copy);
		}
		adw_preferences_group_add(prefs->health_group, row);
		g_ptr_array_add(prefs->health_rows, row);
	}
	g_list_free_full(answers, (GDestroyNotify)ai_provider_health_unref);
}

static void
on_health(AiProviderHealthMonitor *health, const gchar *name, gpointer user_data)
{
	fill_health(user_data);
}

static void
on_check_health(GtkButton *button, gpointer user_data)
{
	Prefs *prefs = user_data;
	AiProviderHealthMonitor *health = ai_gui_hub_get_health(prefs->hub);

	if (!ai_provider_health_monitor_is_checking(health))
		ai_provider_health_monitor_check_all_async(health, prefs->cancellable, NULL, NULL);
}

static void
on_property_switch(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	GObject *provider = g_object_get_data(row, "ai-provider");
	const gchar *name = g_object_get_data(row, "ai-property");

	g_object_set(provider, name,
		adw_switch_row_get_active(ADW_SWITCH_ROW(row)), NULL);
}

static void
on_property_entry(
	GtkEditable *row,
	gpointer     user_data
){
	GObject *provider = g_object_get_data(G_OBJECT(row), "ai-provider");
	GParamSpec *pspec = g_object_get_data(G_OBJECT(row), "ai-pspec");
	GValue value = G_VALUE_INIT;

	if (!ai_gui_value_from_string(&value, pspec,
		gtk_editable_get_text(row)))
	{
		/*
		 * A half-typed number is not an error worth shouting about --
		 * somebody is still typing. The row keeps what it has and the
		 * next keystroke gets another go.
		 */
		g_value_unset(&value);
		gtk_widget_add_css_class(GTK_WIDGET(row), "error");
		return;
	}

	gtk_widget_remove_css_class(GTK_WIDGET(row), "error");
	g_object_set_property(provider, g_param_spec_get_name(pspec), &value);
	g_value_unset(&value);
}

static void
on_property_combo(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	GObject *provider = g_object_get_data(row, "ai-provider");
	GParamSpec *target = g_object_get_data(row, "ai-pspec");
	GEnumClass *klass = g_type_class_ref(G_PARAM_SPEC_VALUE_TYPE(target));
	guint selected = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (selected < klass->n_values)
	{
		g_object_set(provider, g_param_spec_get_name(target),
		             klass->values[selected].value, NULL);
	}

	g_type_class_unref(klass);
}

static GtkWidget *
prefs_property_row(
	GObject    *provider,
	GParamSpec *pspec
){
	GType type = G_PARAM_SPEC_VALUE_TYPE(pspec);
	const gchar *name = g_param_spec_get_name(pspec);
	GtkWidget *row;

	if (type == G_TYPE_BOOLEAN)
	{
		gboolean active = FALSE;

		row = adw_switch_row_new();
		g_object_get(provider, name, &active, NULL);
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), active);
		g_object_set_data(G_OBJECT(row), "ai-provider", provider);
		g_object_set_data_full(G_OBJECT(row), "ai-property", g_strdup(name),
		                       g_free);
		g_signal_connect(row, "notify::active",
		                 G_CALLBACK(on_property_switch), NULL);
	}
	else if (G_TYPE_IS_ENUM(type))
	{
		GEnumClass *klass = g_type_class_ref(type);
		g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
		GValue value = G_VALUE_INIT;
		guint i;

		row = adw_combo_row_new();

		for (i = 0; i < klass->n_values; i++)
			gtk_string_list_append(names, klass->values[i].value_nick);

		adw_combo_row_set_model(ADW_COMBO_ROW(row),
		                        G_LIST_MODEL(g_object_ref(names)));

		g_value_init(&value, type);
		g_object_get_property(provider, name, &value);

		for (i = 0; i < klass->n_values; i++)
		{
			if (klass->values[i].value == g_value_get_enum(&value))
			{
				adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
				break;
			}
		}

		g_value_unset(&value);
		g_type_class_unref(klass);

		g_object_set_data(G_OBJECT(row), "ai-provider", provider);
		g_object_set_data(G_OBJECT(row), "ai-pspec", pspec);
		g_signal_connect(row, "notify::selected",
		                 G_CALLBACK(on_property_combo), NULL);
	}
	else
	{
		g_autofree gchar *text = ai_gui_value_to_string(provider, pspec);

		row = adw_entry_row_new();
		gtk_editable_set_text(GTK_EDITABLE(row), text);
		g_object_set_data(G_OBJECT(row), "ai-provider", provider);
		g_object_set_data(G_OBJECT(row), "ai-pspec", pspec);
		g_signal_connect(row, "changed", G_CALLBACK(on_property_entry), NULL);
	}

	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);

	if (g_param_spec_get_blurb(pspec) != NULL && ADW_IS_ACTION_ROW(row))
	{
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
		                            g_param_spec_get_blurb(pspec));
	}

	return row;
}

/*
 * Skipped because they are set elsewhere in this dialog, or because a
 * free-text row is the wrong shape for them. Everything else the
 * provider exposes appears, including knobs added after this file was
 * written -- which is the point.
 */
static gboolean
prefs_property_hidden(const gchar *name)
{
	static const gchar *hidden[] = {
		"model", "system-prompt", "max-tokens", "config", NULL
	};
	gsize i;

	for (i = 0; hidden[i] != NULL; i++)
	{
		if (g_strcmp0(name, hidden[i]) == 0)
			return TRUE;
	}

	return FALSE;
}

/* Every writable property of the provider in use, the same set
 * `ai --set` reaches: a knob that is added to it is here without a change
 * in this file. */
static GtkWidget *
build_providers(Prefs *prefs)
{
	AiGuiSettings *settings = ai_gui_hub_get_settings(prefs->hub);
	GtkWidget *keep;
	GtkWidget *page = new_page();
	GObject *provider = prefs->session != NULL ? ai_gui_session_get_provider(prefs->session) : NULL;
	GtkWidget *check = gtk_button_new_from_icon_name("view-refresh-symbolic");
	g_autofree GParamSpec **specs = NULL;
	AdwPreferencesGroup *group;
	guint n = 0;
	guint i;

	prefs->health_group = add_group(page, _("Installed and signed in"),
		_("Only looked at: nothing is asked of a model, and nobody is signed in."));
	gtk_widget_add_css_class(check, "flat");
	gtk_widget_set_tooltip_text(check, _("Check again"));
	g_signal_connect(check, "clicked", G_CALLBACK(on_check_health), prefs);
	adw_preferences_group_set_header_suffix(prefs->health_group, check);
	g_signal_connect(ai_gui_hub_get_health(prefs->hub), "changed", G_CALLBACK(on_health), prefs);
	fill_health(prefs);
	on_check_health(NULL, prefs);
	group = add_group(page, _("Between two turns"), NULL);
	keep = switch_row(group, _("Keep the program running"),
		_("Claude Code, Codex and ACP agents answer sooner when they need not start again. One that had nothing to do for five minutes is ended."),
		settings->keep_process);
	own_row(prefs, keep, "notify::active", G_CALLBACK(on_own_switch), &settings->keep_process);
	ai_gui_registry_add_group(ADW_PREFERENCES_PAGE(page), prefs->window);
	if (provider == NULL)
		return page;

	{
		g_autofree gchar *title = g_strdup_printf(_("%s, in this conversation"), ai_provider_get_name(AI_PROVIDER(provider)));

		group = add_group(page, title, _("The same settings as ai --set. They last as long as the conversation is open."));
	}
	specs = g_object_class_list_properties(G_OBJECT_GET_CLASS(provider), &n);
	for (i = 0; i < n; i++)
	{
		if ((specs[i]->flags & G_PARAM_READWRITE) != G_PARAM_READWRITE || (specs[i]->flags & G_PARAM_CONSTRUCT_ONLY) ||
			prefs_property_hidden(g_param_spec_get_name(specs[i])))
			continue;
		adw_preferences_group_add(group, prefs_property_row(provider, specs[i]));
	}
	return page;
}

/* ================================================================
 * Permissions
 * ================================================================ */

static void load_approvals(Prefs *prefs);

typedef struct
{
	AiApprovalStore *store;
	gchar           *id;      /* NULL: all of them */
} Revoke;

static void
revoke_free(gpointer data)
{
	Revoke *revoke = data;

	g_object_unref(revoke->store);
	g_free(revoke->id);
	g_free(revoke);
}

static void
revoke_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	Revoke *revoke = data;
	GError *error = NULL;
	gboolean ok = revoke->id != NULL ? ai_approval_store_revoke(revoke->store, revoke->id, &error)
		: ai_approval_store_clear(revoke->store, NULL, &error);

	if (ok)
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

static void
on_revoked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Prefs *prefs = user_data;
	g_autoptr(GError) error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		ai_gui_window_toast(prefs->window, "%s", error->message);
	}
	load_approvals(prefs);
}

static void
on_revoke(GtkButton *button, gpointer user_data)
{
	Prefs *prefs = user_data;
	Revoke *revoke = g_new0(Revoke, 1);
	g_autoptr(GTask) task = g_task_new(NULL, prefs->cancellable, on_revoked, prefs);

	revoke->store = g_object_ref(ai_gui_hub_get_approvals(prefs->hub));
	revoke->id = g_strdup(g_object_get_data(G_OBJECT(button), "ai-rule"));
	g_task_set_task_data(task, revoke, revoke_free);
	g_task_run_in_thread(task, revoke_thread);
}

static void
approvals_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	GList *rules = ai_approval_store_list(data, NULL, &error);

	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, rules, NULL);
}

static void
on_approvals(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;
	GList *rules = g_task_propagate_pointer(G_TASK(result), &error);
	Prefs *prefs = user_data;
	GList *iter;
	guint i;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	for (i = 0; i < prefs->approval_rows->len; i++)
		adw_preferences_group_remove(prefs->approvals_group, g_ptr_array_index(prefs->approval_rows, i));
	g_ptr_array_set_size(prefs->approval_rows, 0);
	for (iter = rules; iter != NULL; iter = iter->next)
	{
		AiApprovalRule *rule = iter->data;
		g_autofree gchar *what = ai_approval_rule_dup_description(rule);
		g_autofree gchar *when = ai_gui_format_relative_time(ai_approval_rule_get_created_at(rule) / G_USEC_PER_SEC);
		g_autofree gchar *where = g_strdup_printf("%s · %s · %s", ai_gui_provider_label(ai_approval_rule_get_provider(rule)),
			ai_approval_rule_get_project(rule) != NULL ? ai_approval_rule_get_project(rule)
				: ai_approval_rule_get_cwd(rule) != NULL ? ai_approval_rule_get_cwd(rule) : "", when);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *button = gtk_button_new_from_icon_name("user-trash-symbolic");

		row_text(row, what, where);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(button, _("Ask again from now on"));
		g_object_set_data_full(G_OBJECT(button), "ai-rule", g_strdup(ai_approval_rule_get_id(rule)), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_revoke), prefs);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		adw_preferences_group_add(prefs->approvals_group, row);
		g_ptr_array_add(prefs->approval_rows, row);
	}
	if (rules == NULL)
	{
		GtkWidget *row = adw_action_row_new();

		row_text(row, error != NULL ? error->message : _("Nothing is allowed for good"),
			error != NULL ? _("The file is not used until it is cleared.") : NULL);
		if (error != NULL)
		{
			GtkWidget *button = gtk_button_new_with_label(_("Clear it"));

			gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
			g_signal_connect(button, "clicked", G_CALLBACK(on_revoke), prefs);
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		}
		adw_preferences_group_add(prefs->approvals_group, row);
		g_ptr_array_add(prefs->approval_rows, row);
	}
	g_list_free_full(rules, g_object_unref);
}

static void
load_approvals(Prefs *prefs)
{
	g_autoptr(GTask) task = g_task_new(NULL, prefs->cancellable, on_approvals, prefs);

	g_task_set_task_data(task, g_object_ref(ai_gui_hub_get_approvals(prefs->hub)), g_object_unref);
	g_task_run_in_thread(task, approvals_thread);
}

static GtkWidget *
build_permissions(Prefs *prefs)
{
	static const AiPermissionMode modes[] = {
		AI_PERMISSION_MODE_PLAN, AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_ACCEPT_EDITS,
		AI_PERMISSION_MODE_AUTO, AI_PERMISSION_MODE_FULL_ACCESS
	};
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("What runs without asking"),
		_("For new conversations. The one on screen has its own: the button in the message box, or Shift+Tab."));
	const gchar *labels[G_N_ELEMENTS(modes) + 2] = { NULL };
	const gchar *values[G_N_ELEMENTS(modes) + 2] = { NULL };
	guint i;

	labels[0] = _("The provider's own");
	values[0] = "";
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		labels[i + 1] = ai_permission_mode_get_label(modes[i]);
		values[i + 1] = ai_permission_mode_to_string(modes[i]);
	}
	config_combo(prefs, group, _("Permission mode"), NULL, "ui.permission-mode", FALSE, labels, values,
		ai_config_get_permission_mode(config, "ai-gui"));
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		GtkWidget *row = adw_action_row_new();

		row_text(row, labels[i + 1], ai_permission_mode_get_description(modes[i]));
		adw_preferences_group_add(group, row);
	}
	prefs->approvals_group = add_group(page, _("Allowed for good"),
		_("What was answered with \"always\", exactly as it was shown then, and nothing like it."));
	load_approvals(prefs);
	return page;
}

/* ================================================================
 * Keys
 * ================================================================ */

static void
on_profile(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	gchar **values = g_object_get_data(row, "ai-values");
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at == GTK_INVALID_LIST_POSITION)
		return;
	/* at once, and then for the next start */
	ai_keymap_set_profile(ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window)),
		ai_keymap_profile_from_string(values[at]));
	save(prefs, FALSE, "ui.keymap", values[at]);
}

static void
sync_key(Prefs *prefs, GtkWidget *label, const gchar *action)
{
	AiKeymap *keymap = ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window));
	g_auto(GStrv) keys = ai_keymap_dup_keys(keymap, action);
	g_autofree gchar *text = NULL;

	if (keys != NULL && keys[0] != NULL)
	{
		guint i;
		GString *joined = g_string_new(NULL);

		for (i = 0; keys[i] != NULL && i < 3; i++)
		{
			g_autofree gchar *shown = ai_keymap_dup_shown(keymap, keys[i]);

			g_string_append_printf(joined, "%s%s", i > 0 ? "   " : "", shown);
		}
		text = g_string_free(joined, FALSE);
	}
	gtk_label_set_text(GTK_LABEL(label), text != NULL ? text : "");
	gtk_widget_set_visible(label, text != NULL);
}

static void
capture_stop(Prefs *prefs)
{
	if (prefs->capture_timer != NULL)
	{
		g_source_destroy(prefs->capture_timer);
		g_clear_pointer(&prefs->capture_timer, g_source_unref);
	}
	if (prefs->capture_label != NULL)
	{
		gtk_widget_remove_css_class(prefs->capture_label, "ai-capturing");
		sync_key(prefs, prefs->capture_label, prefs->capture_action);
	}
	prefs->capture_row = NULL;
	prefs->capture_label = NULL;
	g_clear_pointer(&prefs->capture_action, g_free);
}

/* The person's own list with @line added, and without what it replaces. */
static void
save_binding(Prefs *prefs, const gchar *sequence, const gchar *action)
{
	g_auto(GStrv) old = ai_config_dup_bindings(ai_gui_hub_get_config(prefs->hub), "ai-gui");
	g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; old != NULL && old[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(old[i], "=", 2);
		const gchar *does = parts[1] != NULL ? g_strstrip(parts[1]) : "";

		/* One that was made here for the same action, or for the same keys. */
		if (g_strcmp0(does, action) == 0 || (sequence != NULL && g_strcmp0(g_strstrip(parts[0]), sequence) == 0))
			continue;
		g_ptr_array_add(lines, g_strdup(old[i]));
	}
	if (sequence != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("%s = %s", sequence, action);

		if (!ai_keymap_binding_is_valid(line, &error))
		{
			ai_gui_window_toast(prefs->window, "%s", error->message);
			return;
		}
		g_ptr_array_add(lines, g_steal_pointer(&line));
	}
	g_ptr_array_add(lines, NULL);
	/* In force at once; the file follows. */
	g_list_free_full(ai_keymap_set_user_bindings(ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window)),
		(const gchar * const *)lines->pdata), g_free);
	save_list(prefs, FALSE, "ui.bindings", (const gchar * const *)lines->pdata);
}

typedef struct
{
	Prefs *prefs;
	gchar *sequence;
	gchar *action;
} Rebind;

static void
on_rebind_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Rebind *rebind = user_data;

	if (g_strcmp0(adw_alert_dialog_choose_finish(ADW_ALERT_DIALOG(source), result), "take") == 0 &&
		adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(rebind->prefs->window)) != NULL)
		save_binding(rebind->prefs, rebind->sequence, rebind->action);
	g_free(rebind->sequence);
	g_free(rebind->action);
	g_free(rebind);
}

static void
capture_finish(Prefs *prefs)
{
	AiKeymap *keymap = ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window));
	g_autofree gchar *sequence = g_strdup(prefs->capture_keys->str);
	g_autofree gchar *action = g_strdup(prefs->capture_action);
	const gchar *taken;

	capture_stop(prefs);
	if (*sequence == '\0')
		return;
	taken = ai_keymap_lookup(keymap, AI_KEYMAP_STATE_GLOBAL, sequence);
	if (taken != NULL && g_strcmp0(taken, action) != 0)
	{
		g_autofree gchar *shown = ai_key_sequence_describe(sequence);
		g_autofree gchar *title = g_strdup_printf(_("%s is taken"), shown);
		g_autofree gchar *body = g_strdup_printf(_("It runs \"%s\". Shall it run \"%s\" instead?"), taken, action);
		AdwDialog *dialog = adw_alert_dialog_new(title, body);
		Rebind *rebind = g_new0(Rebind, 1);

		rebind->prefs = prefs;
		rebind->sequence = g_steal_pointer(&sequence);
		rebind->action = g_steal_pointer(&action);
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "keep", _("Keep it"), "take", _("Take it"), NULL);
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "keep");
		adw_alert_dialog_choose(ADW_ALERT_DIALOG(dialog), GTK_WIDGET(prefs->dialog), NULL, on_rebind_answer, rebind);
		return;
	}
	save_binding(prefs, sequence, action);
}

static gboolean
on_capture_pause(gpointer user_data)
{
	Prefs *prefs = user_data;

	g_clear_pointer(&prefs->capture_timer, g_source_unref);
	capture_finish(prefs);
	return G_SOURCE_REMOVE;
}

/* Keys go to the binding that is being typed and nowhere else. */
static gboolean
on_capture_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	Prefs *prefs = user_data;
	g_autofree gchar *key = NULL;
	g_autofree gchar *shown = NULL;

	if (prefs->capture_row == NULL)
		return GDK_EVENT_PROPAGATE;
	key = ai_gui_keys_name(GTK_WIDGET(prefs->dialog), keyval, keycode, state);
	if (key == NULL)
		return GDK_EVENT_STOP;
	if (g_str_equal(key, "ESC") && prefs->capture_keys->len == 0)
	{
		capture_stop(prefs);
		return GDK_EVENT_STOP;
	}
	if (prefs->capture_timer != NULL)
	{
		g_source_destroy(prefs->capture_timer);
		g_clear_pointer(&prefs->capture_timer, g_source_unref);
	}
	if (g_str_equal(key, "RET") && prefs->capture_keys->len > 0)
	{
		capture_finish(prefs);
		return GDK_EVENT_STOP;
	}
	g_string_append_printf(prefs->capture_keys, "%s%s", prefs->capture_keys->len > 0 ? " " : "", key);
	shown = g_strdup_printf("%s …", prefs->capture_keys->str);
	gtk_label_set_text(GTK_LABEL(prefs->capture_label), shown);
	prefs->capture_timer = g_timeout_source_new(PREFS_SEQUENCE_PAUSE_MS);
	g_source_set_callback(prefs->capture_timer, on_capture_pause, prefs, NULL);
	g_source_attach(prefs->capture_timer, g_main_context_get_thread_default());
	return GDK_EVENT_STOP;
}

static void
on_rebind(AdwActionRow *row, gpointer user_data)
{
	Prefs *prefs = user_data;

	capture_stop(prefs);
	prefs->capture_row = GTK_WIDGET(row);
	prefs->capture_label = g_object_get_data(G_OBJECT(row), "ai-key-label");
	prefs->capture_action = g_strdup(g_object_get_data(G_OBJECT(row), "ai-action-name"));
	g_string_truncate(prefs->capture_keys, 0);
	gtk_label_set_text(GTK_LABEL(prefs->capture_label), _("Press the keys…"));
	gtk_widget_set_visible(prefs->capture_label, TRUE);
	gtk_widget_add_css_class(prefs->capture_label, "ai-capturing");
}

static void
on_reset_binding(GtkButton *button, gpointer user_data)
{
	capture_stop(user_data);
	save_binding(user_data, NULL, g_object_get_data(G_OBJECT(button), "ai-action-name"));
}

static void
sync_keys_below(Prefs *prefs, GtkWidget *widget)
{
	GtkWidget *child;
	GtkWidget *label = g_object_get_data(G_OBJECT(widget), "ai-key-label");

	if (label != NULL && label != prefs->capture_label)
		sync_key(prefs, label, g_object_get_data(G_OBJECT(widget), "ai-action-name"));
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		sync_keys_below(prefs, child);
}

static void
on_keymap_changed(AiKeymap *keymap, gpointer user_data)
{
	Prefs *prefs = user_data;

	sync_keys_below(prefs, prefs->stack);
}

static gint
group_rank(const gchar *group)
{
	static const gchar *order[] = {
		"Keys and help", "Sessions", "Projects", "Window", "Transcript", "Composer"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(order); i++)
		if (g_str_equal(order[i], group))
			return (gint)i;
	return (gint)i;
}

static gint
compare_groups(const gchar *a, const gchar *b)
{
	gint rank = group_rank(a) - group_rank(b);

	return rank != 0 ? rank : g_strcmp0(a, b);
}

static void
binding_row(Prefs *prefs, AdwPreferencesGroup *group, const gchar *name)
{
	AiActions *actions = ai_gui_window_get_actions(prefs->window);
	GtkWidget *row = adw_action_row_new();
	GtkWidget *key = gtk_label_new(NULL);
	GtkWidget *reset = gtk_button_new_from_icon_name("edit-undo-symbolic");

	row_text(row, ai_actions_get_description(actions, name), name);
	gtk_widget_add_css_class(key, "ai-key");
	gtk_widget_set_valign(key, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(reset, "flat");
	gtk_widget_set_valign(reset, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(reset, _("Back to the profile's key"));
	g_object_set_data_full(G_OBJECT(reset), "ai-action-name", g_strdup(name), g_free);
	g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_binding), prefs);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), key);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), reset);
	g_object_set_data(G_OBJECT(row), "ai-key-label", key);
	g_object_set_data_full(G_OBJECT(row), "ai-action-name", g_strdup(name), g_free);
	sync_key(prefs, key, name);
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
	g_signal_connect(row, "activated", G_CALLBACK(on_rebind), prefs);
	adw_preferences_group_add(group, row);
}

static GtkWidget *
build_keys(Prefs *prefs)
{
	static const gchar *labels[] = {
		N_("None: the desktop's usual shortcuts"), N_("Doom Emacs: modal, Space as the leader"),
		N_("GNU Emacs: chords, C-c as the leader"), N_("vim: modal, g as the leader"), NULL
	};
	static const gchar *values[] = { "none", "doom", "emacs", "vim", NULL };
	const gchar *translated[G_N_ELEMENTS(labels)] = { NULL };
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AiActions *actions = ai_gui_window_get_actions(prefs->window);
	AiKeymap *keymap = ai_gui_keys_get_keymap(ai_gui_window_get_keys(prefs->window));
	AdwPreferencesGroup *group = add_group(page, _("Style"), _("ui.keymap in config.yaml. docs/keys.org has every key."));
	GList *conflicts;
	GList *all;
	GList *iter;
	g_autoptr(GPtrArray) groups = g_ptr_array_new();
	GtkWidget *row;
	guint i;

	for (i = 0; labels[i] != NULL; i++)
		translated[i] = _(labels[i]);
	row = combo_row(group, _("Keys"), NULL, translated, values, ai_keymap_profile_to_string(ai_keymap_get_profile(keymap)));
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_profile), prefs);
	config_spin(prefs, group, _("Which-key delay"),
		_("Milliseconds before the keys that may follow are listed"), "ui.which-key-delay", FALSE, 0, 5000, 100,
		(gint)ai_config_get_which_key_delay(config, "ai-gui"));

	conflicts = ai_keymap_dup_conflicts(keymap);
	if (conflicts != NULL)
	{
		group = add_group(page, _("Bindings that can never run"), _("A shorter one of yours begins them."));
		for (iter = conflicts; iter != NULL; iter = iter->next)
		{
			row = adw_action_row_new();
			row_text(row, iter->data, NULL);
			adw_preferences_group_add(group, row);
		}
		g_list_free_full(conflicts, g_free);
	}

	/* One row an action, under the library's headings. Press it, then the
	 * keys: a pause or Enter ends them, Escape leaves it as it was. */
	all = ai_actions_list(actions);
	for (iter = all; iter != NULL; iter = iter->next)
	{
		const gchar *in = ai_actions_get_group(actions, ai_candidate_get_value(iter->data));

		/* in the order of the keys' own documentation */
		if (in != NULL && !g_ptr_array_find_with_equal_func(groups, in, g_str_equal, NULL))
			g_ptr_array_add(groups, (gpointer)in);
	}
	g_ptr_array_sort_values(groups, (GCompareFunc)compare_groups);
	for (i = 0; i < groups->len; i++)
	{
		const gchar *heading = g_ptr_array_index(groups, i);

		group = add_group(page, heading, i == 0 ? _("Choose a row and press the keys. A pause ends them.") : NULL);
		for (iter = all; iter != NULL; iter = iter->next)
			if (g_strcmp0(ai_actions_get_group(actions, ai_candidate_get_value(iter->data)), heading) == 0)
				binding_row(prefs, group, ai_candidate_get_value(iter->data));
	}
	g_list_free_full(all, (GDestroyNotify)ai_candidate_free);
	g_signal_connect(keymap, "changed", G_CALLBACK(on_keymap_changed), prefs);
	return page;
}

/* ================================================================
 * Appearance
 * ================================================================ */

static void
on_theme(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	gchar **values = g_object_get_data(row, "ai-values");
	const gchar *which = g_object_get_data(row, "ai-which");
	AiGuiSettings *settings = ai_gui_hub_get_settings(prefs->hub);
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at == GTK_INVALID_LIST_POSITION)
		return;
	if (which == NULL)
	{
		settings->follow_scheme = FALSE;
		ai_gui_window_set_theme(prefs->window, values[at]);
		return;
	}
	g_set_str(g_str_equal(which, "dark") ? &settings->dark_theme : &settings->light_theme, values[at]);
	own_changed(prefs);
}

static void
on_scheme(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	gchar **values = g_object_get_data(row, "ai-values");
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	if (at == GTK_INVALID_LIST_POSITION)
		return;
	ai_gui_window_set_color_scheme(prefs->window, values[at]);
	own_changed(prefs);
}

static void
on_follow(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	AiGuiSettings *settings = ai_gui_hub_get_settings(prefs->hub);

	settings->follow_scheme = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
	if (!settings->follow_scheme)
		ai_gui_style_set_theme(settings->theme);
	own_changed(prefs);
}

static void
on_font(GObject *button, GParamSpec *pspec, gpointer user_data)
{
	const PangoFontDescription *font = gtk_font_dialog_button_get_font_desc(GTK_FONT_DIALOG_BUTTON(button));

	g_set_str((gchar **)g_object_get_data(button, "ai-member"), font != NULL ? pango_font_description_get_family(font) : NULL);
	own_changed(user_data);
}

static void
on_font_reset(GtkButton *reset, gpointer user_data)
{
	g_set_str((gchar **)g_object_get_data(G_OBJECT(reset), "ai-member"), NULL);
	own_changed(user_data);
}

static void
font_row(Prefs *prefs, AdwPreferencesGroup *group, const gchar *title, gchar **member, const gchar *fallback)
{
	GtkWidget *row = adw_action_row_new();
	GtkWidget *button = gtk_font_dialog_button_new(gtk_font_dialog_new());
	GtkWidget *reset = gtk_button_new_from_icon_name("edit-undo-symbolic");
	PangoFontDescription *font = pango_font_description_from_string(*member != NULL ? *member : fallback);

	row_text(row, title, NULL);
	gtk_font_dialog_button_set_level(GTK_FONT_DIALOG_BUTTON(button), GTK_FONT_LEVEL_FAMILY);
	gtk_font_dialog_button_set_font_desc(GTK_FONT_DIALOG_BUTTON(button), font);
	pango_font_description_free(font);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_object_set_data(G_OBJECT(button), "ai-member", member);
	g_signal_connect(button, "notify::font-desc", G_CALLBACK(on_font), prefs);
	gtk_widget_add_css_class(reset, "flat");
	gtk_widget_set_valign(reset, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(reset, _("The desktop's own"));
	g_object_set_data(G_OBJECT(reset), "ai-member", member);
	g_signal_connect(reset, "clicked", G_CALLBACK(on_font_reset), prefs);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), reset);
	adw_preferences_group_add(group, row);
}

static void
import_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	gchar *name = ai_theme_registry_import(ai_theme_registry_get_default(), data, FALSE, &error);

	if (name != NULL)
		g_task_return_pointer(task, name, g_free);
	else
		g_task_return_error(task, error);
}

static void
on_theme_imported(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = g_task_propagate_pointer(G_TASK(result), &error);

	if (name == NULL)
	{
		ai_gui_window_toast(window, "%s", error->message);
		return;
	}
	ai_gui_window_set_theme(window, name);
	ai_gui_window_toast(window, _("Imported the theme %s"), name);
}

static void
on_theme_file(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
	g_autofree gchar *path = file != NULL ? g_file_get_path(file) : NULL;
	g_autoptr(GTask) task = NULL;

	if (path == NULL)
		return;
	task = g_task_new(NULL, NULL, on_theme_imported, g_object_ref(window));
	g_task_set_task_data(task, g_steal_pointer(&path), g_free);
	g_task_run_in_thread(task, import_thread);
}

static void
on_import_theme(GtkButton *button, gpointer user_data)
{
	Prefs *prefs = user_data;
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();

	gtk_file_dialog_set_title(dialog, _("Import a theme"));
	gtk_file_dialog_open(dialog, GTK_WINDOW(prefs->window), NULL, on_theme_file, g_object_ref(prefs->window));
}

static GtkWidget *
build_appearance(Prefs *prefs)
{
	static const gchar *schemes[] = { "system", "light", "dark", NULL };
	static const gchar *motions[] = { "system", "reduced", "full", NULL };
	const gchar *scheme_labels[] = { _("Follow the desktop"), _("Light"), _("Dark"), NULL };
	const gchar *motion_labels[] = { _("As the desktop says"), _("Reduced"), _("Full"), NULL };
	GtkWidget *page = new_page();
	AiGuiSettings *settings = ai_gui_hub_get_settings(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("Theme"),
		_("The palettes ai-tui has as well. Themes of your own go into ~/.config/ai-glib/themes."));
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	GtkWidget *import = gtk_button_new_with_label(_("Import…"));
	GtkWidget *row;
	guint i;

	for (i = 0; i < ai_theme_count(); i++)
		g_ptr_array_add(names, (gpointer)ai_theme_get(i)->name);
	g_ptr_array_add(names, NULL);
	gtk_widget_add_css_class(import, "flat");
	gtk_widget_set_tooltip_text(import, _("An ai-glib, base16 or VS Code theme file"));
	g_signal_connect(import, "clicked", G_CALLBACK(on_import_theme), prefs);
	adw_preferences_group_set_header_suffix(group, import);
	row = combo_row(group, _("Theme"), _("The theme prompt (M-x themes) tries each one as you go through them"),
		(const gchar * const *)names->pdata, (const gchar * const *)names->pdata, ai_gui_style_get_theme());
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_theme), prefs);
	row = switch_row(group, _("One for light and one for dark"), _("Changes with the desktop"), settings->follow_scheme);
	g_signal_connect(row, "notify::active", G_CALLBACK(on_follow), prefs);
	row = combo_row(group, _("When it is light"), NULL, (const gchar * const *)names->pdata,
		(const gchar * const *)names->pdata, settings->light_theme);
	g_object_set_data(G_OBJECT(row), "ai-which", (gpointer)"light");
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_theme), prefs);
	row = combo_row(group, _("When it is dark"), NULL, (const gchar * const *)names->pdata,
		(const gchar * const *)names->pdata, settings->dark_theme);
	g_object_set_data(G_OBJECT(row), "ai-which", (gpointer)"dark");
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_theme), prefs);
	row = combo_row(group, _("Light or dark"), _("For the themes without colours of their own, and for the two above"),
		scheme_labels, schemes, ai_gui_style_get_color_scheme());
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_scheme), prefs);

	group = add_group(page, _("Text and room"), NULL);
	font_row(prefs, group, _("Font"), &settings->font, "Sans");
	font_row(prefs, group, _("Code font"), &settings->mono_font, "Monospace");
	row = spin_row(group, _("Text size"), _("Points; 0 is the desktop's"), 0, 32, 1, settings->font_size);
	own_row(prefs, row, "notify::value", G_CALLBACK(on_own_spin), &settings->font_size);
	row = spin_row(group, _("Zoom"), _("Percent of everything; Ctrl++, Ctrl+- and Ctrl+0"), 50, 300, 10, settings->zoom);
	own_row(prefs, row, "notify::value", G_CALLBACK(on_own_spin), &settings->zoom);
	row = switch_row(group, _("Compact"), _("Less room around rows"), settings->compact);
	own_row(prefs, row, "notify::active", G_CALLBACK(on_own_switch), &settings->compact);

	row = switch_row(group, _("Colours from a language server"),
		_("For the code in a finished answer: clangd, pylsp, rust-analyzer, gopls or typescript-language-server where it is installed. AI_LSP=off turns it off everywhere."),
		settings->semantic_colours);
	own_row(prefs, row, "notify::active", G_CALLBACK(on_own_switch), &settings->semantic_colours);

	group = add_group(page, _("Easier on the eyes"), NULL);
	row = combo_row(group, _("Motion"), NULL, motion_labels, motions, settings->motion);
	own_row(prefs, row, "notify::selected", G_CALLBACK(on_own_combo), &settings->motion);
	row = switch_row(group, _("No transparency"), _("Plain surfaces without shadows"), settings->opaque);
	own_row(prefs, row, "notify::active", G_CALLBACK(on_own_switch), &settings->opaque);
	return page;
}

/* ================================================================
 * The rest of config.yaml
 * ================================================================ */

static void
on_notify_command(AdwEntryRow *row, gpointer user_data)
{
	Prefs *prefs = user_data;
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(row));
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *none[] = { NULL };

	if (*text == '\0')
		save_list(prefs, TRUE, "notifications.command", none);
	else if (g_shell_parse_argv(text, NULL, &argv, &error))
		save_list(prefs, TRUE, "notifications.command", (const gchar * const *)argv);
	else
		ai_gui_window_toast(prefs->window, "%s", error->message);
}

static GtkWidget *
build_notifications(Prefs *prefs)
{
	static const gchar *kinds[][3] = {
		{ "notifications.needs-you", N_("Something needs you"), N_("A permission, a question or a plan to look at") },
		{ "notifications.finished", N_("A turn has finished"), NULL },
		{ "notifications.failed", N_("A turn has failed"), NULL },
		{ "notifications.limit-reset", N_("A usage limit is over"), NULL },
		{ "notifications.pull-request", N_("A watched pull request changed"), NULL }
	};
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("Tell me when"),
		_("And you are not looking at that conversation. In config.yaml, for every ai-glib program."));
	g_auto(GStrv) argv = ai_config_dup_notify_command(config);
	g_autoptr(GString) line = g_string_new(NULL);
	GtkWidget *row;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
		config_switch(prefs, group, _(kinds[i][1]), kinds[i][2] != NULL ? _(kinds[i][2]) : NULL, kinds[i][0], TRUE,
			ai_config_get_notify(config, kinds[i][0] + strlen("notifications.")));
	group = add_group(page, _("How"), NULL);
	config_switch(prefs, group, _("Show what was said"), _("Notifications can be read on a locked screen"),
		"notifications.show-content", TRUE, ai_config_get_notify_show_content(config));
	for (i = 0; argv != NULL && argv[i] != NULL; i++)
	{
		g_autofree gchar *word = g_shell_quote(argv[i]);

		g_string_append_printf(line, "%s%s", i > 0 ? " " : "", word);
	}
	row = entry_row(group, _("Run a program as well"), line->str);
	g_signal_connect(row, "apply", G_CALLBACK(on_notify_command), prefs);
	return page;
}

static GtkWidget *
build_writing(Prefs *prefs)
{
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("Titles, branch names, commit messages"),
		_("Worked out on this machine unless a provider is chosen here. Each of them is a request, and most providers charge for it."));
	GList *names = ai_provider_factory_list_names();
	g_autoptr(GPtrArray) labels = g_ptr_array_new();
	g_autoptr(GPtrArray) values = g_ptr_array_new();
	GList *iter;

	g_ptr_array_add(labels, (gpointer)_("None"));
	g_ptr_array_add(values, (gpointer)"none");
	for (iter = names; iter != NULL; iter = iter->next)
	{
		g_ptr_array_add(labels, (gpointer)ai_gui_provider_label(iter->data));
		g_ptr_array_add(values, iter->data);
	}
	g_ptr_array_add(labels, NULL);
	g_ptr_array_add(values, NULL);
	config_combo(prefs, group, _("Provider"), NULL, "text-generation.provider", TRUE,
		(const gchar * const *)labels->pdata, (const gchar * const *)values->pdata,
		ai_config_get_text_generation_provider(config) != NULL ? ai_config_get_text_generation_provider(config) : "none");
	g_list_free_full(names, g_free);
	config_entry(prefs, group, _("Model (empty for the provider's own)"), "text-generation.model", TRUE,
		ai_config_get_text_generation_model(config));
	group = add_group(page, _("After a turn"), NULL);
	config_switch(prefs, group, _("Suggest what to ask next"),
		_("In grey in the message box, until Tab takes it. A request to the provider of the conversation, or the one above, after every turn."),
		"text-generation.suggest-prompts", TRUE, ai_config_get_suggest_prompts(config));
	return page;
}

static void
on_cleanup(GObject *row, GParamSpec *pspec, gpointer user_data)
{
	Prefs *prefs = user_data;
	GPtrArray *rows = g_object_get_data(G_OBJECT(prefs->dialog), "ai-cleanup");
	g_autoptr(GPtrArray) words = g_ptr_array_new();
	guint i;

	for (i = 0; i < rows->len; i++)
		if (adw_switch_row_get_active(ADW_SWITCH_ROW(g_ptr_array_index(rows, i))))
			g_ptr_array_add(words, g_object_get_data(g_ptr_array_index(rows, i), "ai-word"));
	g_ptr_array_add(words, NULL);
	save_list(prefs, TRUE, "worktrees.cleanup", (const gchar * const *)words->pdata);
}

static GtkWidget *
build_worktrees(Prefs *prefs)
{
	static const gchar *policies[][2] = {
		{ "merged", N_("Its branch was merged") },
		{ "idle", N_("Nobody has used it for a while") },
		{ "settled", N_("Its session is settled") }
	};
	GtkWidget *page = new_page();
	AiConfig *config = ai_gui_hub_get_config(prefs->hub);
	AdwPreferencesGroup *group = add_group(page, _("New worktrees"), _("In config.yaml, for every ai-glib program."));
	g_autofree gchar *location = ai_config_dup_worktree_location(config);
	g_auto(GStrv) cleanup = ai_config_dup_worktree_cleanup(config);
	GPtrArray *rows = g_ptr_array_new();
	guint i;

	config_entry(prefs, group, _("Where they go (empty for beside the repository)"), "worktrees.location", TRUE, location);
	config_entry(prefs, group, _("Branch names begin with"), "worktrees.branch-prefix", TRUE,
		ai_config_get_worktree_branch_prefix(config));
	group = add_group(page, _("What \"ai worktree clean\" removes"),
		_("Nothing goes by itself, and never one with something in it that is nowhere else: changes, commits, ignored files. With all of these off it takes merged and settled ones."));
	g_object_set_data_full(G_OBJECT(prefs->dialog), "ai-cleanup", rows, (GDestroyNotify)g_ptr_array_unref);
	for (i = 0; i < G_N_ELEMENTS(policies); i++)
	{
		GtkWidget *row = switch_row(group, _(policies[i][1]), NULL,
			cleanup != NULL && g_strv_contains((const gchar * const *)cleanup, policies[i][0]));

		g_object_set_data(G_OBJECT(row), "ai-word", (gpointer)policies[i][0]);
		g_ptr_array_add(rows, row);
		g_signal_connect(row, "notify::active", G_CALLBACK(on_cleanup), prefs);
	}
	config_spin(prefs, group, _("A while is"), _("Days"), "worktrees.idle-days", TRUE, 1, 3650, 1,
		(gint)ai_config_get_worktree_idle_days(config));
	return page;
}

/* ---- Prices ---- */

static void
prices_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_task_return_pointer(task, ai_price_book_new_default(), g_object_unref);
}

static void
on_prices(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiPriceBook) book = g_task_propagate_pointer(G_TASK(result), NULL);
	Prefs *prefs = user_data;
	AdwPreferencesGroup *group;
	GList *models;
	GList *iter;
	guint shown = 0;

	if (book == NULL)
		return;
	group = g_object_get_data(G_OBJECT(prefs->dialog), "ai-prices");
	{
		g_autofree gchar *about = g_strdup_printf(_("%u models, as of %s. US dollars for a million tokens, in and out."),
			ai_price_book_get_n_models(book), ai_price_book_get_updated(book) != NULL ? ai_price_book_get_updated(book) : "?");

		adw_preferences_group_set_description(group, about);
	}
	if (prefs->session == NULL)
		return;
	models = ai_model_catalog_list(ai_gui_hub_get_catalog(prefs->hub), ai_gui_session_get_provider_id(prefs->session), FALSE);
	for (iter = models; iter != NULL && shown < 40; iter = iter->next)
	{
		const gchar *model = ai_model_info_get_id(iter->data);
		gdouble in = -1.0;
		gdouble out = -1.0;
		g_autofree gchar *price = NULL;
		GtkWidget *row;
		GtkWidget *label;

		if (ai_price_book_lookup(book, model, g_get_real_time(), &in, &out, NULL, NULL))
			price = g_strdup_printf("$%.2f  /  $%.2f", in, out);
		row = adw_action_row_new();
		row_text(row, model, NULL);
		label = gtk_label_new(price != NULL ? price : _("no price known"));
		gtk_widget_add_css_class(label, "dim-label");
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), label);
		adw_preferences_group_add(group, row);
		shown++;
	}
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);
}

static void
on_open_prices(GtkButton *button, gpointer user_data)
{
	Prefs *prefs = user_data;
	g_autofree gchar *path = ai_price_book_dup_user_path();

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), path);
	ai_gui_window_toast(prefs->window, _("Copied %s"), path);
}

static GtkWidget *
build_usage(Prefs *prefs)
{
	GtkWidget *page = new_page();
	g_autofree gchar *path = ai_price_book_dup_user_path();
	AdwPreferencesGroup *group = add_group(page, _("Your own prices"),
		_("A file of the same form as the one ai-glib ships; what it says wins. docs/store.org has an example."));
	GtkWidget *row = adw_action_row_new();
	GtkWidget *copy = gtk_button_new_from_icon_name("edit-copy-symbolic");
	g_autoptr(GTask) task = NULL;

	row_text(row, _("Prices"), path);
	gtk_widget_add_css_class(copy, "flat");
	gtk_widget_set_valign(copy, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(copy, _("Copy the path"));
	g_signal_connect(copy, "clicked", G_CALLBACK(on_open_prices), prefs);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), copy);
	adw_preferences_group_add(group, row);
	group = add_group(page, _("This provider's models"), NULL);
	g_object_set_data(G_OBJECT(prefs->dialog), "ai-prices", group);
	task = g_task_new(NULL, prefs->cancellable, on_prices, prefs);
	g_task_run_in_thread(task, prices_thread);
	return page;
}

/* ================================================================
 * The dialog
 * ================================================================ */

static const struct
{
	const gchar *id;
	const gchar *title;
	const gchar *icon;
	GtkWidget *(*build)(Prefs *prefs);
} PAGES[] = {
	{ "general", N_("General"), "emblem-system-symbolic", build_general },
	{ "providers", N_("Providers"), "network-server-symbolic", build_providers },
	{ "permissions", N_("Permissions"), "security-high-symbolic", build_permissions },
	{ "keys", N_("Keys"), "input-keyboard-symbolic", build_keys },
	{ "appearance", N_("Appearance"), "applications-graphics-symbolic", build_appearance },
	{ "notifications", N_("Notifications"), "preferences-system-notifications-symbolic", build_notifications },
	{ "writing", N_("Small texts"), "document-edit-symbolic", build_writing },
	{ "worktrees", N_("Worktrees"), "folder-symbolic", build_worktrees },
	{ "usage", N_("Prices"), "view-list-symbolic", build_usage }
};

const gchar *
ai_gui_prefs_css(void)
{
	return
	".ai-prefs-list { background: transparent; }\n"
	".ai-prefs-list row { border-radius: 9px; padding: 7px 10px; }\n"
	".ai-registry-command { padding: 12px; }\n"
	".ai-capturing { color: @accent_color; opacity: 1; }\n";
}

static gboolean
mentions(const gchar *text, const gchar *needle)
{
	g_autofree gchar *folded = text != NULL ? g_utf8_casefold(text, -1) : NULL;

	return folded != NULL && strstr(folded, needle) != NULL;
}

/* Hides the rows without @needle in them, and says whether one is left. */
static gboolean
filter_below(GtkWidget *widget, const gchar *needle)
{
	GtkWidget *child;
	gboolean any = FALSE;

	if (ADW_IS_PREFERENCES_ROW(widget))
	{
		gboolean match = needle == NULL || mentions(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(widget)), needle) ||
			(ADW_IS_ACTION_ROW(widget) && mentions(adw_action_row_get_subtitle(ADW_ACTION_ROW(widget)), needle));

		gtk_widget_set_visible(widget, match);
		return match;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		any = filter_below(child, needle) || any;
	if (ADW_IS_PREFERENCES_GROUP(widget))
		gtk_widget_set_visible(widget, any || needle == NULL);
	return any;
}

static void
show_page(Prefs *prefs, guint at)
{
	gtk_stack_set_visible_child_name(GTK_STACK(prefs->stack), PAGES[at].id);
	adw_navigation_page_set_title(ADW_NAVIGATION_PAGE(prefs->content_title), _(PAGES[at].title));
}

static void
on_search(GtkSearchEntry *entry, gpointer user_data)
{
	Prefs *prefs = user_data;
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(entry));
	g_autofree gchar *needle = *text != '\0' ? g_utf8_casefold(text, -1) : NULL;
	gint first = -1;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(PAGES); i++)
	{
		gboolean any = filter_below(gtk_stack_get_child_by_name(GTK_STACK(prefs->stack), PAGES[i].id), needle);
		GtkWidget *row = GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(prefs->list), (gint)i));

		gtk_widget_set_visible(row, any || needle == NULL);
		if (any && first < 0)
			first = (gint)i;
	}
	if (needle != NULL && first >= 0)
		gtk_list_box_select_row(GTK_LIST_BOX(prefs->list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(prefs->list), first));
}

static void
on_page_selected(GtkListBox *list, GtkListBoxRow *row, gpointer user_data)
{
	if (row != NULL)
		show_page(user_data, (guint)gtk_list_box_row_get_index(row));
}

static void
on_page_activated(GtkListBox *list, GtkListBoxRow *row, gpointer user_data)
{
	Prefs *prefs = user_data;

	adw_navigation_split_view_set_show_content(ADW_NAVIGATION_SPLIT_VIEW(prefs->split), TRUE);
}

/* Escape in the search field is Escape in the dialog. */
static void
on_search_stopped(GtkSearchEntry *entry, gpointer user_data)
{
	Prefs *prefs = user_data;

	if (*gtk_editable_get_text(GTK_EDITABLE(entry)) != '\0')
		gtk_editable_set_text(GTK_EDITABLE(entry), "");
	else
		adw_dialog_close(prefs->dialog);
}

static void
on_closed(AdwDialog *dialog, gpointer user_data)
{
}

void
ai_gui_prefs_present(AiGuiWindow *window, const gchar *page)
{
	Prefs *prefs;
	GtkWidget *side = adw_toolbar_view_new();
	GtkWidget *content = adw_toolbar_view_new();
	GtkWidget *search = gtk_search_entry_new();
	GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkEventController *keys = gtk_event_controller_key_new();
	AdwBreakpoint *narrow;
	AiGuiSession *session;
	guint at = 0;
	guint i;

	g_return_if_fail(AI_GUI_IS_WINDOW(window));

	prefs = g_new0(Prefs, 1);
	session = ai_gui_window_get_session(window);
	prefs->window = g_object_ref(window);
	prefs->hub = g_object_ref(ai_gui_window_get_hub(window));
	prefs->session = session != NULL && ai_gui_session_get_open(session) ? g_object_ref(session) : NULL;
	prefs->cancellable = g_cancellable_new();
	prefs->health_rows = g_ptr_array_new();
	prefs->approval_rows = g_ptr_array_new();
	prefs->capture_keys = g_string_new(NULL);
	prefs->dialog = adw_dialog_new();
	adw_dialog_set_title(prefs->dialog, _("Preferences"));
	adw_dialog_set_content_width(prefs->dialog, 860);
	adw_dialog_set_content_height(prefs->dialog, 640);
	gtk_widget_set_size_request(GTK_WIDGET(prefs->dialog), 340, 300);
	/* The dialog owns the state for exactly as long as it exists: the
	 * closure's destroy notify is the point of this handler. */
	g_signal_connect_data(prefs->dialog, "closed", G_CALLBACK(on_closed), prefs, prefs_free, 0);

	prefs->filling = TRUE;
	prefs->list = gtk_list_box_new();
	gtk_widget_add_css_class(prefs->list, "ai-prefs-list");
	gtk_widget_add_css_class(prefs->list, "navigation-sidebar");
	prefs->stack = gtk_stack_new();
	for (i = 0; i < G_N_ELEMENTS(PAGES); i++)
	{
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *label = gtk_label_new(_(PAGES[i].title));

		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name(PAGES[i].icon));
		gtk_box_append(GTK_BOX(row), label);
		gtk_list_box_append(GTK_LIST_BOX(prefs->list), row);
		gtk_stack_add_named(GTK_STACK(prefs->stack), PAGES[i].build(prefs), PAGES[i].id);
		if (g_strcmp0(page, PAGES[i].id) == 0)
			at = i;
	}
	prefs->filling = FALSE;
	g_signal_connect(prefs->list, "row-selected", G_CALLBACK(on_page_selected), prefs);
	g_signal_connect(prefs->list, "row-activated", G_CALLBACK(on_page_activated), prefs);

	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(search), _("Search the settings"));
	g_signal_connect(search, "search-changed", G_CALLBACK(on_search), prefs);
	g_signal_connect(search, "stop-search", G_CALLBACK(on_search_stopped), prefs);
	gtk_widget_set_margin_start(search, 10);
	gtk_widget_set_margin_end(search, 10);
	gtk_box_append(GTK_BOX(left), search);
	{
		GtkWidget *scroller = gtk_scrolled_window_new();

		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), prefs->list);
		gtk_widget_set_vexpand(scroller, TRUE);
		gtk_box_append(GTK_BOX(left), scroller);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(side), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(side), left);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(content), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(content), prefs->stack);

	prefs->split = adw_navigation_split_view_new();
	prefs->content_title = GTK_WIDGET(adw_navigation_page_new(content, _(PAGES[at].title)));
	adw_navigation_split_view_set_sidebar(ADW_NAVIGATION_SPLIT_VIEW(prefs->split),
		adw_navigation_page_new(side, _("Preferences")));
	adw_navigation_split_view_set_content(ADW_NAVIGATION_SPLIT_VIEW(prefs->split),
		ADW_NAVIGATION_PAGE(prefs->content_title));
	adw_navigation_split_view_set_min_sidebar_width(ADW_NAVIGATION_SPLIT_VIEW(prefs->split), 200);
	adw_navigation_split_view_set_max_sidebar_width(ADW_NAVIGATION_SPLIT_VIEW(prefs->split), 230);
	adw_dialog_set_child(prefs->dialog, prefs->split);
	narrow = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 620px"));
	adw_breakpoint_add_setters(narrow, G_OBJECT(prefs->split), "collapsed", TRUE, NULL);
	adw_dialog_add_breakpoint(prefs->dialog, narrow);

	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_capture_key), prefs);
	gtk_widget_add_controller(GTK_WIDGET(prefs->dialog), keys);
	gtk_list_box_select_row(GTK_LIST_BOX(prefs->list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(prefs->list), (gint)at));
	show_page(prefs, at);
	if (page != NULL)
		adw_navigation_split_view_set_show_content(ADW_NAVIGATION_SPLIT_VIEW(prefs->split), TRUE);
	adw_dialog_set_focus(prefs->dialog, search);
	adw_dialog_present(prefs->dialog, GTK_WIDGET(window));
}
