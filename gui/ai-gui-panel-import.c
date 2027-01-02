/*
 * ai-gui-panel-import.c - Conversations other programs have, to go on with here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Claude Code, Codex, Grok Build, OpenCode, Cursor and Antigravity keep
 * their own sessions.  This lists them, shows what was said, and makes a
 * conversation of one.  Their files are read and never written.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

#define LIST_MAX     (200)     /* for each program */
#define PREVIEW_LAST (12)      /* what was said last */
#define PREVIEW_CHARS (1200)

typedef struct
{
	gboolean  all;          /* every project, not this one */
	gboolean  listing_all;  /* as the list on screen was asked for */
	gchar    *reading;      /* whose preview is on its way */
	gchar    *read_id;
	GObject  *read;         /* AiNativeSession: the one that is shown */
	gchar    *read_error;
} State;

static void
state_free(gpointer data)
{
	State *self = data;

	g_free(self->reading);
	g_free(self->read_id);
	g_free(self->read_error);
	g_clear_object(&self->read);
	g_free(self);
}

/* ---- the list -------------------------------------------------------------------- */

typedef struct
{
	GPtrArray *found;       /* AiNativeSessionInfo, newest first */
	GString   *problems;    /* what could not be read, and why */
} Found;

static void
found_free(gpointer data)
{
	Found *found = data;

	g_ptr_array_unref(found->found);
	g_string_free(found->problems, TRUE);
	g_free(found);
}

static gint
newest_first(gconstpointer a, gconstpointer b)
{
	gint64 left = ai_native_session_info_get_updated(*(AiNativeSessionInfo * const *)a);
	gint64 right = ai_native_session_info_get_updated(*(AiNativeSessionInfo * const *)b);

	return left < right ? 1 : left > right ? -1 : 0;
}

/* @input is the project, or NULL for all of them. */
static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiConfig) config = ai_config_new();
	GList *names = ai_provider_factory_list_names();
	GList *name;
	Found *found = g_new0(Found, 1);

	found->found = g_ptr_array_new_with_free_func(g_object_unref);
	found->problems = g_string_new(NULL);
	for (name = names; name != NULL && !g_cancellable_is_cancelled(cancellable); name = name->next)
	{
		g_autoptr(GObject) client = NULL;
		g_autoptr(GError) problem = NULL;
		g_autofree gchar *root = NULL;
		GList *list;
		GList *l;

		/* claude-tmux writes what claude-code writes */
		if (ai_native_session_kind_for_provider(name->data) == AI_NATIVE_SESSION_UNSUPPORTED ||
		    g_str_equal(name->data, "claude-tmux"))
			continue;
		/* A client knows where its program keeps them, for this account. */
		client = ai_provider_factory_new_from_string(name->data, config, NULL);
		if (client == NULL || !AI_IS_CLI_CLIENT(client))
			continue;
		root = ai_cli_client_dup_native_session_root(AI_CLI_CLIENT(client));
		if (root == NULL)
			continue;
		list = ai_native_session_list(name->data, root, input, LIST_MAX, cancellable, &problem);
		for (l = list; l != NULL; l = l->next)
			g_ptr_array_add(found->found, l->data);
		g_list_free(list);
		if (problem != NULL && !g_error_matches(problem, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_string_append_printf(found->problems, "%s%s: %s", found->problems->len > 0 ? ". " : "",
			                       ai_gui_provider_label(name->data), problem->message);
	}
	g_list_free_full(names, g_free);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
	{
		found_free(found);
		return NULL;
	}
	g_ptr_array_sort(found->found, newest_first);
	return found;
}

static gchar *
info_id(AiNativeSessionInfo *info)
{
	return g_strdup_printf("%s %s", ai_native_session_info_get_provider(info), ai_native_session_info_get_path(info) != NULL
		? ai_native_session_info_get_path(info) : ai_native_session_info_get_session_id(info));
}

/* The conversation here that goes on with it, if there is one. */
static AiGuiSession *
here_already(AiGuiKit *kit, AiNativeSessionInfo *info)
{
	return ai_gui_kit_window(kit) != NULL ? ai_gui_window_find_native(ai_gui_kit_window(kit),
		ai_native_session_info_get_provider(info), ai_native_session_info_get_session_id(info)) : NULL;
}

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	Found *found = result;
	GPtrArray *rows;
	g_autofree gchar *caption = NULL;
	guint i;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	caption = g_strdup_printf(ngettext_gui("%u session %s", "%u sessions %s", found->found->len), found->found->len,
	                          self->listing_all ? _("of every project") : _("of this project"));
	ai_gui_kit_set_caption(kit, caption);
	if (found->found->len == 0)
	{
		g_autofree gchar *words = g_strdup_printf("%s%s%s", self->listing_all ? _("No program that is known here has one.")
			: _("No other program has one of this project. Press a for those of every project."),
			found->problems->len > 0 ? "\n\n" : "", found->problems->str);

		ai_gui_kit_show_empty(kit, "document-open-symbolic", _("Nothing to take over"), words);
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < found->found->len; i++)
	{
		AiNativeSessionInfo *info = g_ptr_array_index(found->found, i);
		const gchar *title = ai_native_session_info_get_title(info);
		const gchar *directory = ai_native_session_info_get_directory(info);
		g_autofree gchar *id = info_id(info);
		g_autofree gchar *project = self->listing_all && directory != NULL ? ai_project_label_for_path(directory) : NULL;
		g_autofree gchar *about = g_strdup_printf("%s%s%s", ai_gui_provider_label(ai_native_session_info_get_provider(info)),
			project != NULL ? " \xc2\xb7 " : "", project != NULL ? project : "");
		AiGuiRow *row = ai_gui_row_new(id, title != NULL && *title != '\0' ? title : _("(nothing was asked)"), about);

		row->meta = ai_gui_kit_dup_time(ai_native_session_info_get_updated(info));
		row->icon = "user-available-symbolic";
		if (here_already(kit, info) != NULL)
			ai_gui_row_set_badge(row, _("here"), AI_GUI_TONE_OK);
		ai_gui_row_set_data(row, g_object_ref(info), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	ai_gui_kit_take_rows(kit, rows);
	if (found->problems->len > 0)
		ai_gui_kit_show_error(kit, found->problems->str);
}

static void
on_refresh(AiGuiKit *kit)
{
	State *self = ai_gui_kit_state(kit);

	/* without a conversation there is no project to ask about */
	self->listing_all = self->all || ai_gui_kit_directory(kit) == NULL;
	ai_gui_kit_show_loading(kit, _("Looking for what other programs have\xe2\x80\xa6"));
	ai_gui_kit_load(kit, do_list, self->listing_all ? NULL : g_strdup(ai_gui_kit_directory(kit)), g_free, on_listed, found_free);
}

/* ---- the preview -------------------------------------------------------------------- */

static gpointer
do_read(gpointer input, GCancellable *cancellable, GError **error)
{
	return ai_native_session_info_read(input, error);
}

static void
on_read(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);

	g_clear_pointer(&self->read_error, g_free);
	g_set_object(&self->read, result);
	if (error != NULL)
		self->read_error = g_strdup(error->message);
	g_free(self->read_id);
	self->read_id = g_steal_pointer(&self->reading);
	ai_gui_kit_update_detail(kit);
}

static void
preview_items(GtkWidget *page, AiNativeSession *session)
{
	guint n = ai_native_session_get_n_items(session);
	guint said = 0;
	guint from;
	guint i;

	/* from the end: what one goes on with */
	for (from = n; from > 0 && said < PREVIEW_LAST; from--)
	{
		AiNativeItemKind kind = AI_NATIVE_ITEM_USER;

		ai_native_session_get_item(session, from - 1, &kind, NULL, NULL, NULL, NULL, NULL);
		said += kind == AI_NATIVE_ITEM_USER || kind == AI_NATIVE_ITEM_ASSISTANT;
	}
	if (from > 0)
		ai_gui_card_text(ai_gui_card_new(page, NULL), _("Only the end is shown here. All of it comes along."), FALSE, TRUE);
	for (i = from; i < n; i++)
	{
		AiNativeItemKind kind = AI_NATIVE_ITEM_USER;
		const gchar *text = NULL;
		g_autofree gchar *shown = NULL;
		gint64 when = 0;
		g_autofree gchar *ago = NULL;
		GtkWidget *card;

		ai_native_session_get_item(session, i, &kind, &text, NULL, NULL, &when, NULL);
		if (kind != AI_NATIVE_ITEM_USER && kind != AI_NATIVE_ITEM_ASSISTANT)
			continue;
		if (text != NULL && g_utf8_strlen(text, -1) > PREVIEW_CHARS)
		{
			g_autofree gchar *begin = g_utf8_substring(text, 0, PREVIEW_CHARS);

			shown = g_strconcat(begin, "\xe2\x80\xa6", NULL);
		}
		ago = when > 0 ? ai_gui_kit_dup_time(when) : NULL;
		card = ai_gui_card_new(page, NULL);
		ai_gui_card_fact(card, kind == AI_NATIVE_ITEM_USER ? _("Asked") : _("Answered"), ago != NULL ? ago : " ", AI_GUI_TONE_DIM);
		if (kind == AI_NATIVE_ITEM_USER)
			ai_gui_card_text(card, shown != NULL ? shown : text, FALSE, FALSE);
		else
			ai_gui_card_markdown(card, shown != NULL ? shown : text);
	}
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);
	AiNativeSessionInfo *info = row->data;
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *size = ai_native_session_info_get_size(info) > 0 ? g_format_size(ai_native_session_info_get_size(info)) : NULL;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("Program"), ai_gui_provider_label(ai_native_session_info_get_provider(info)), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Folder"), ai_native_session_info_get_directory(info), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Last used"), row->meta, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Size"), size, AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("File"), ai_native_session_info_get_path(info), AI_GUI_TONE_DIM);
	if (g_strcmp0(self->read_id, row->id) == 0)
	{
		if (self->read_error != NULL)
			ai_gui_card_text(ai_gui_card_new(page, _("It cannot be read")), self->read_error, FALSE, FALSE);
		else if (self->read != NULL)
		{
			if (ai_native_session_get_compacted(AI_NATIVE_SESSION(self->read)))
				ai_gui_card_text(ai_gui_card_new(page, NULL),
				                 _("It was compacted: what was said before that is a summary."), FALSE, TRUE);
			preview_items(page, AI_NATIVE_SESSION(self->read));
		}
		return page;
	}
	if (g_strcmp0(self->reading, row->id) != 0)
	{
		g_free(self->reading);
		self->reading = g_strdup(row->id);
		ai_gui_kit_load_detail(kit, do_read, g_object_ref(info), g_object_unref, on_read, g_object_unref);
	}
	ai_gui_card_text(ai_gui_card_new(page, NULL), _("Reading it\xe2\x80\xa6"), FALSE, TRUE);
	return page;
}

/* ---- taking one over ------------------------------------------------------------------ */

typedef struct
{
	GPtrArray *wanted;      /* AiNativeSessionInfo */
	gchar     *directory;   /* for one whose folder has gone */
	GPtrArray *threads;     /* AiThread: what came of it */
	guint      moved;
} Import;

static void
import_free(gpointer data)
{
	Import *import = data;

	g_ptr_array_unref(import->wanted);
	g_ptr_array_unref(import->threads);
	g_free(import->directory);
	g_free(import);
}

static gpointer
do_import(gpointer input, GCancellable *cancellable, GError **error)
{
	Import *import = input;
	guint i;

	for (i = 0; i < import->wanted->len; i++)
	{
		AiNativeSessionInfo *info = g_ptr_array_index(import->wanted, i);
		const gchar *directory = ai_native_session_info_get_directory(info);
		g_autoptr(AiNativeSession) session = NULL;
		AiThread *thread;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return NULL;
		session = ai_native_session_info_read(info, error);
		if (session == NULL)
			return NULL;
		thread = ai_thread_new_from_native_session(session, directory != NULL ? directory : import->directory,
			ai_native_session_info_get_title(info));
		if (directory != NULL && !g_file_test(directory, G_FILE_TEST_IS_DIR))
		{
			/* The program finds its session by the folder, so without that
			 * the new one goes on with the words. */
			ai_thread_set_field(thread, "directory", import->directory);
			ai_thread_set_field(thread, "native-session-id", NULL);
			import->moved++;
		}
		g_ptr_array_add(import->threads, thread);
	}
	return import;
}

static void
on_imported(AiGuiKit *kit, gpointer result, const GError *error)
{
	Import *import = result;
	guint i;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (ai_gui_kit_window(kit) == NULL)
		return;
	for (i = 0; i < import->threads->len; i++)
		ai_gui_window_adopt_thread(ai_gui_kit_window(kit), g_ptr_array_index(import->threads, i), i == import->threads->len - 1);
	if (import->moved > 0)
		ai_gui_kit_say(kit, _("Its folder has gone, so it goes on in this one, with what was said and not what was done"));
	else
		ai_gui_kit_say(kit, ngettext_gui("%u conversation taken over", "%u conversations taken over", import->threads->len),
		               import->threads->len);
	ai_gui_kit_refresh(kit);
}

static void
act_import(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GPtrArray) rows = ai_gui_kit_dup_marked(kit);
	g_autofree gchar *doing = NULL;
	Import *import;
	guint i;

	if (rows->len == 1 && here_already(kit, ((AiGuiRow *)g_ptr_array_index(rows, 0))->data) != NULL)
	{
		ai_gui_window_go_to_session(ai_gui_kit_window(kit), here_already(kit, ((AiGuiRow *)g_ptr_array_index(rows, 0))->data));
		return;
	}
	import = g_new0(Import, 1);
	import->wanted = g_ptr_array_new_with_free_func(g_object_unref);
	import->threads = g_ptr_array_new_with_free_func(g_object_unref);
	import->directory = ai_gui_kit_directory(kit) != NULL ? g_strdup(ai_gui_kit_directory(kit)) : g_strdup(g_get_home_dir());
	for (i = 0; i < rows->len; i++)
	{
		AiNativeSessionInfo *info = ((AiGuiRow *)g_ptr_array_index(rows, i))->data;

		if (here_already(kit, info) == NULL)
			g_ptr_array_add(import->wanted, g_object_ref(info));
	}
	ai_gui_kit_unmark_all(kit);
	doing = import->wanted->len == 1 ? g_strdup_printf(_("Taking over \xe2\x80\x9c%s\xe2\x80\x9d"), ((AiGuiRow *)g_ptr_array_index(rows, 0))->title)
		: g_strdup_printf(_("Taking over %u conversations"), import->wanted->len);
	/* the result is the input, which the kit frees */
	ai_gui_kit_act(kit, doing, do_import, import, import_free, on_imported, NULL);
}

static void
act_all(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);

	self->all = !self->all;
	ai_gui_kit_refresh(kit);
}

static const AiGuiAct ACTS[] = {
	{ "i", N_("Go on with it here"), NULL, AI_GUI_ACT_PRIMARY, act_import, NULL },
	{ "a", N_("This project, or all of them"), "view-grid-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_all, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	State *self = ai_gui_kit_state(kit);

	self->all = g_strcmp0(argument, "all") == 0;
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
import_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->all = g_strcmp0(argument, "all") == 0;
	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_marks(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "import", on_go);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_import = {
	"import", N_("Other programs' sessions"), "document-open-symbolic", "import-sessions", FALSE,
	import_create, ai_gui_kit_set_session, ai_gui_kit_key
};
