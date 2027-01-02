/*
 * ai-gui-sidebar-model.c - The rows of the session list
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include "ai-gui-sidebar-model.h"
#include "ai-gui-i18n.h"

/* ================================================================
 * A row
 * ================================================================ */

struct _AiGuiSidebarRow
{
	GObject parent_instance;

	AiGuiSidebarRowKind  kind;
	AiGuiSession *session;
	gchar        *title;
	gchar        *key;
	guint         count;
	gboolean      collapsed;
	gboolean      project;
};

G_DEFINE_FINAL_TYPE(AiGuiSidebarRow, ai_gui_sidebar_row, G_TYPE_OBJECT)

static void
ai_gui_sidebar_row_finalize(GObject *object)
{
	AiGuiSidebarRow *self = AI_GUI_SIDEBAR_ROW(object);

	g_clear_object(&self->session);
	g_free(self->title);
	g_free(self->key);
	G_OBJECT_CLASS(ai_gui_sidebar_row_parent_class)->finalize(object);
}

static void
ai_gui_sidebar_row_class_init(AiGuiSidebarRowClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_gui_sidebar_row_finalize;
}

static void
ai_gui_sidebar_row_init(AiGuiSidebarRow *self)
{
}

AiGuiSidebarRowKind
ai_gui_sidebar_row_get_kind(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), AI_GUI_SIDEBAR_HEADING);
	return self->kind;
}

AiGuiSession *
ai_gui_sidebar_row_get_session(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), NULL);
	return self->session;
}

const gchar *
ai_gui_sidebar_row_get_title(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), NULL);
	return self->title;
}

const gchar *
ai_gui_sidebar_row_get_key(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), NULL);
	return self->key;
}

guint
ai_gui_sidebar_row_get_count(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), 0);
	return self->count;
}

gboolean
ai_gui_sidebar_row_get_collapsed(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), FALSE);
	return self->collapsed;
}

gboolean
ai_gui_sidebar_row_get_is_project(AiGuiSidebarRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_ROW(self), FALSE);
	return self->project;
}

/* ================================================================
 * The model
 * ================================================================ */

struct _AiGuiSidebarModel
{
	GObject parent_instance;

	AiGuiSessionStore *store;
	GPtrArray         *rows;
	GHashTable        *watched;       /* the sessions, referenced */
	GSource           *refresh;
	gchar             *project;
	gchar             *needle;
	gboolean           show_archived;
	gchar            **collapsed;
	gchar            **order;
};

static void model_list_init(GListModelInterface *iface);
static void model_schedule(AiGuiSidebarModel *self);

G_DEFINE_FINAL_TYPE_WITH_CODE(AiGuiSidebarModel, ai_gui_sidebar_model, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, model_list_init))

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static GType
model_get_item_type(GListModel *model)
{
	return AI_GUI_TYPE_SIDEBAR_ROW;
}

static guint
model_get_n_items(GListModel *model)
{
	return AI_GUI_SIDEBAR_MODEL(model)->rows->len;
}

static gpointer
model_get_item(GListModel *model, guint position)
{
	AiGuiSidebarModel *self = AI_GUI_SIDEBAR_MODEL(model);

	return position < self->rows->len ? g_object_ref(g_ptr_array_index(self->rows, position)) : NULL;
}

static void
model_list_init(GListModelInterface *iface)
{
	iface->get_item_type = model_get_item_type;
	iface->get_n_items = model_get_n_items;
	iface->get_item = model_get_item;
}

static guint
order_of(AiGuiSidebarModel *self, const gchar *project)
{
	guint i;

	for (i = 0; self->order != NULL && self->order[i] != NULL; i++)
		if (strcmp(self->order[i], project) == 0)
			return i;
	return G_MAXUINT;
}

static gint
compare_projects(AiGuiSidebarModel *self, const gchar *a, const gchar *b)
{
	guint first = order_of(self, a);
	guint second = order_of(self, b);

	if (first != second)
		return first < second ? -1 : 1;
	return ai_project_compare_paths(a, b);
}

/* The groups, from the top: pinned, the projects, and what is put away. */
static guint
group_of(AiGuiSession *session)
{
	switch (ai_gui_session_get_lifecycle(session))
	{
		case AI_THREAD_PINNED:   return 0;
		case AI_THREAD_SNOOZED:  return 2;
		case AI_THREAD_SETTLED:  return 3;
		case AI_THREAD_ARCHIVED: return 4;
		case AI_THREAD_ACTIVE:
		default:                 return 1;
	}
}

static gint
compare_sessions(gconstpointer a, gconstpointer b, gpointer user_data)
{
	AiGuiSidebarModel *self = user_data;
	AiGuiSession *first = *(AiGuiSession * const *)a;
	AiGuiSession *second = *(AiGuiSession * const *)b;
	guint group = group_of(first);
	gint order;

	if (group != group_of(second))
		return group < group_of(second) ? -1 : 1;
	if (group == 1)
	{
		order = compare_projects(self, ai_gui_session_get_project(first), ai_gui_session_get_project(second));
		if (order != 0)
			return order;
	}
	/* the library's order, which never calls two of them equal */
	return ai_thread_compare(ai_gui_session_get_thread(first), ai_gui_session_get_thread(second),
		g_get_real_time());
}

static gboolean
matches(AiGuiSidebarModel *self, AiGuiSession *session)
{
	g_autofree gchar *label = NULL;
	g_autofree gchar *text = NULL;
	const gchar *model;
	const gchar *branch;
	const gchar *preview;

	if (self->needle == NULL)
		return TRUE;
	label = ai_project_label_for_path(ai_gui_session_get_project(session));
	model = ai_gui_session_get_model(session);
	branch = ai_gui_session_get_field(session, "branch");
	preview = ai_gui_session_get_field(session, "preview");
	text = g_strdup_printf("%s %s %s %s %s %s", ai_gui_session_get_title(session), label,
		branch != NULL ? branch : "", ai_gui_session_get_provider_name(session),
		model != NULL ? model : "", preview != NULL ? preview : "");
	/* Every word somewhere in it. Letters of a word apart from each other
	 * match nearly anything in a text this long. */
	{
		g_auto(GStrv) words = g_str_tokenize_and_fold(self->needle, NULL, NULL);
		g_autofree gchar *folded = g_utf8_casefold(text, -1);
		guint i;

		for (i = 0; words[i] != NULL; i++)
		{
			g_autofree gchar *word = g_utf8_casefold(words[i], -1);

			if (strstr(folded, word) == NULL)
				return FALSE;
		}
	}
	return TRUE;
}

static AiGuiSidebarRow *
new_heading(AiGuiSidebarModel *self, const gchar *title, const gchar *key, gboolean project)
{
	AiGuiSidebarRow *row = g_object_new(AI_GUI_TYPE_SIDEBAR_ROW, NULL);

	row->kind = AI_GUI_SIDEBAR_HEADING;
	row->title = g_strdup(title);
	row->key = g_strdup(key);
	row->project = project;
	/* what is searched for is not hidden in a folded group */
	row->collapsed = self->needle == NULL && self->collapsed != NULL &&
		g_strv_contains((const gchar * const *)self->collapsed, key);
	return row;
}

static gboolean
same_row(AiGuiSidebarRow *a, AiGuiSidebarRow *b)
{
	return a->kind == b->kind && a->session == b->session && a->count == b->count &&
		a->collapsed == b->collapsed && g_strcmp0(a->key, b->key) == 0 && g_strcmp0(a->title, b->title) == 0;
}

static GPtrArray *
build_rows(AiGuiSidebarModel *self)
{
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) sessions = g_ptr_array_new();
	AiGuiSidebarRow *heading = NULL;
	guint i;

	for (i = 0; i < ai_gui_session_store_get_n_sessions(self->store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);

		if (self->project != NULL && g_strcmp0(self->project, ai_gui_session_get_project(session)) != 0)
			continue;
		if (ai_gui_session_get_lifecycle(session) == AI_THREAD_ARCHIVED && !self->show_archived &&
			self->needle == NULL)
			continue;
		if (matches(self, session))
			g_ptr_array_add(sessions, session);
	}
	g_ptr_array_sort_with_data(sessions, compare_sessions, self);
	for (i = 0; i < sessions->len; i++)
	{
		static const gchar *names[] = { N_("Pinned"), NULL, N_("Snoozed"), N_("Settled"), N_("Archived") };
		static const gchar *keys[] = { "pinned", NULL, "snoozed", "settled", "archived" };
		AiGuiSession *session = g_ptr_array_index(sessions, i);
		guint group = group_of(session);
		const gchar *key = group == 1 ? ai_gui_session_get_project(session) : keys[group];
		AiGuiSidebarRow *row;

		if (heading == NULL || g_strcmp0(heading->key, key) != 0)
		{
			g_autofree gchar *label = group == 1 ? ai_project_label_for_path(key) : g_strdup(_(names[group]));

			heading = new_heading(self, label, key, group == 1);
			g_ptr_array_add(rows, heading);
		}
		heading->count++;
		if (heading->collapsed)
			continue;
		row = g_object_new(AI_GUI_TYPE_SIDEBAR_ROW, NULL);
		row->kind = AI_GUI_SIDEBAR_SESSION;
		row->session = g_object_ref(session);
		g_ptr_array_add(rows, row);
	}
	return rows;
}

void
ai_gui_sidebar_model_refresh(AiGuiSidebarModel *self)
{
	g_autoptr(GPtrArray) old = NULL;
	GPtrArray *rows;
	guint front = 0;
	guint back = 0;

	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	if (self->refresh != NULL)
	{
		g_source_destroy(self->refresh);
		g_clear_pointer(&self->refresh, g_source_unref);
	}
	rows = build_rows(self);
	old = self->rows;
	/* What is the same at both ends stays the same object, so that a list
	 * view keeps its rows, its focus and its place. */
	while (front < old->len && front < rows->len &&
		same_row(g_ptr_array_index(old, front), g_ptr_array_index(rows, front)))
		front++;
	while (back < old->len - front && back < rows->len - front &&
		same_row(g_ptr_array_index(old, old->len - 1 - back), g_ptr_array_index(rows, rows->len - 1 - back)))
		back++;
	{
		guint i;

		for (i = 0; i < front; i++)
		{
			g_object_unref(rows->pdata[i]);
			rows->pdata[i] = g_object_ref(old->pdata[i]);
		}
		for (i = 1; i <= back; i++)
		{
			g_object_unref(rows->pdata[rows->len - i]);
			rows->pdata[rows->len - i] = g_object_ref(old->pdata[old->len - i]);
		}
	}
	self->rows = rows;
	if (old->len - front - back > 0 || rows->len - front - back > 0)
		g_list_model_items_changed(G_LIST_MODEL(self), front, old->len - front - back, rows->len - front - back);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static gboolean
on_refresh(gpointer user_data)
{
	AiGuiSidebarModel *self = user_data;

	g_clear_pointer(&self->refresh, g_source_unref);
	ai_gui_sidebar_model_refresh(self);
	return G_SOURCE_REMOVE;
}

/* Changes come in bursts, and some from inside another model's signal:
 * once, at the next turn of the loop. */
static void
model_schedule(AiGuiSidebarModel *self)
{
	if (self->refresh != NULL)
		return;
	self->refresh = g_idle_source_new();
	g_source_set_priority(self->refresh, G_PRIORITY_DEFAULT);
	g_source_set_callback(self->refresh, on_refresh, self, NULL);
	g_source_attach(self->refresh, g_main_context_get_thread_default());
}

static void
on_session_notify(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	/* What the order, the groups, the search and the rail are made of.
	 * Not ::activity, which changes many times a second. */
	static const gchar *names[] = {
		"project", "lifecycle", "updated-at", "title", "unread", "state", "preview", NULL
	};

	if (g_strv_contains(names, g_param_spec_get_name(pspec)))
		model_schedule(user_data);
}

static void
unwatch(gpointer key, gpointer value, gpointer user_data)
{
	g_signal_handlers_disconnect_by_data(key, user_data);
}

static void
on_store_changed(GListModel *store, guint position, guint removed, guint added, gpointer user_data)
{
	AiGuiSidebarModel *self = user_data;
	guint i;

	if (removed > 0)
	{
		GHashTableIter iter;
		gpointer session;

		g_hash_table_iter_init(&iter, self->watched);
		while (g_hash_table_iter_next(&iter, &session, NULL))
		{
			if (ai_gui_session_store_find(self->store, session, NULL))
				continue;
			g_signal_handlers_disconnect_by_data(session, self);
			g_hash_table_iter_remove(&iter);
		}
	}
	for (i = position; i < position + added; i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);

		if (g_hash_table_add(self->watched, g_object_ref(session)))
			g_signal_connect(session, "notify", G_CALLBACK(on_session_notify), self);
	}
	/* A removed session must not be drawn again. */
	if (removed > 0)
		ai_gui_sidebar_model_refresh(self);
	else
		model_schedule(self);
}

AiGuiSidebarModel *
ai_gui_sidebar_model_new(AiGuiSessionStore *store)
{
	AiGuiSidebarModel *self;

	g_return_val_if_fail(AI_GUI_IS_SESSION_STORE(store), NULL);

	self = g_object_new(AI_GUI_TYPE_SIDEBAR_MODEL, NULL);
	self->store = g_object_ref(store);
	g_signal_connect(store, "items-changed", G_CALLBACK(on_store_changed), self);
	on_store_changed(G_LIST_MODEL(store), 0, 0, ai_gui_session_store_get_n_sessions(store), self);
	ai_gui_sidebar_model_refresh(self);
	return self;
}

void
ai_gui_sidebar_model_set_project(AiGuiSidebarModel *self, const gchar *project)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	if (g_set_str(&self->project, project))
		ai_gui_sidebar_model_refresh(self);
}

const gchar *
ai_gui_sidebar_model_get_project(AiGuiSidebarModel *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), NULL);
	return self->project;
}

void
ai_gui_sidebar_model_set_search(AiGuiSidebarModel *self, const gchar *needle)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	if (needle != NULL && *needle == '\0')
		needle = NULL;
	if (g_set_str(&self->needle, needle))
		ai_gui_sidebar_model_refresh(self);
}

void
ai_gui_sidebar_model_set_show_archived(AiGuiSidebarModel *self, gboolean show)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	if (self->show_archived == show)
		return;
	self->show_archived = show;
	ai_gui_sidebar_model_refresh(self);
}

gboolean
ai_gui_sidebar_model_get_show_archived(AiGuiSidebarModel *self)
{
	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), FALSE);
	return self->show_archived;
}

void
ai_gui_sidebar_model_set_collapsed(AiGuiSidebarModel *self, const gchar * const *keys)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	g_strfreev(self->collapsed);
	self->collapsed = g_strdupv((gchar **)keys);
	ai_gui_sidebar_model_refresh(self);
}

gchar **
ai_gui_sidebar_model_toggle(AiGuiSidebarModel *self, const gchar *key)
{
	GStrvBuilder *builder;
	gboolean had = FALSE;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), NULL);

	builder = g_strv_builder_new();
	for (i = 0; self->collapsed != NULL && self->collapsed[i] != NULL; i++)
	{
		if (g_strcmp0(self->collapsed[i], key) == 0)
			had = TRUE;
		else
			g_strv_builder_add(builder, self->collapsed[i]);
	}
	if (!had)
		g_strv_builder_add(builder, key);
	g_strfreev(self->collapsed);
	self->collapsed = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	ai_gui_sidebar_model_refresh(self);
	return g_strdupv(self->collapsed);
}

void
ai_gui_sidebar_model_set_project_order(AiGuiSidebarModel *self, const gchar * const *projects)
{
	g_return_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self));

	g_strfreev(self->order);
	self->order = g_strdupv((gchar **)projects);
	ai_gui_sidebar_model_refresh(self);
}

gint
ai_gui_sidebar_model_find(AiGuiSidebarModel *self, AiGuiSession *session)
{
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), -1);

	for (i = 0; session != NULL && i < self->rows->len; i++)
		if (((AiGuiSidebarRow *)g_ptr_array_index(self->rows, i))->session == session)
			return (gint)i;
	return -1;
}

AiGuiSession *
ai_gui_sidebar_model_step(AiGuiSidebarModel *self, AiGuiSession *from, gint direction)
{
	gint at;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), NULL);

	if (self->rows->len == 0)
		return NULL;
	at = ai_gui_sidebar_model_find(self, from);
	if (at < 0 && direction < 0)
		at = 0;
	for (i = 0; i < self->rows->len; i++)
	{
		AiGuiSidebarRow *row;

		at = (at + (direction < 0 ? -1 : 1) + (gint)self->rows->len) % (gint)self->rows->len;
		row = g_ptr_array_index(self->rows, (guint)at);
		if (row->session != NULL)
			return row->session;
	}
	return NULL;
}

/* ================================================================
 * Projects
 * ================================================================ */

void
ai_gui_project_free(AiGuiProject *project)
{
	if (project == NULL)
		return;
	g_free(project->path);
	g_free(project->label);
	g_free(project);
}

static gint
compare_project_rows(gconstpointer a, gconstpointer b, gpointer user_data)
{
	return compare_projects(user_data, (*(AiGuiProject * const *)a)->path, (*(AiGuiProject * const *)b)->path);
}

static guint
urgency(AiGuiSessionState state)
{
	switch (state)
	{
		case AI_GUI_SESSION_WAITING: return 3;
		case AI_GUI_SESSION_FAILED:  return 2;
		case AI_GUI_SESSION_WORKING: return 1;
		case AI_GUI_SESSION_IDLE:
		default:                     return 0;
	}
}

GPtrArray *
ai_gui_sidebar_model_dup_projects(AiGuiSidebarModel *self)
{
	GPtrArray *projects = g_ptr_array_new_with_free_func((GDestroyNotify)ai_gui_project_free);
	g_autoptr(GHashTable) known = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;

	g_return_val_if_fail(AI_GUI_IS_SIDEBAR_MODEL(self), projects);

	for (i = 0; i < ai_gui_session_store_get_n_sessions(self->store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);
		AiGuiSessionState state = ai_gui_session_get_state(session);
		const gchar *path = ai_gui_session_get_project(session);
		AiGuiProject *project;

		if (ai_gui_session_get_lifecycle(session) == AI_THREAD_ARCHIVED)
			continue;
		project = g_hash_table_lookup(known, path);
		if (project == NULL)
		{
			project = g_new0(AiGuiProject, 1);
			project->path = g_strdup(path);
			project->label = ai_project_label_for_path(path);
			g_hash_table_insert(known, project->path, project);
			g_ptr_array_add(projects, project);
		}
		project->n_sessions++;
		if (ai_gui_session_get_unread(session))
			project->n_unread++;
		/* a failure somebody has seen is no news in the rail */
		if (state == AI_GUI_SESSION_FAILED && !ai_gui_session_get_unread(session))
			state = AI_GUI_SESSION_IDLE;
		if (urgency(state) > urgency(project->state))
			project->state = state;
	}
	g_ptr_array_sort_with_data(projects, compare_project_rows, self);
	return projects;
}

gchar *
ai_gui_initials(const gchar *name)
{
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;
	gboolean start = TRUE;

	for (p = name != NULL ? name : ""; *p != '\0' && g_utf8_strlen(out->str, -1) < 2; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (!g_unichar_isalnum(c))
		{
			start = TRUE;
			continue;
		}
		if (start)
			g_string_append_unichar(out, g_unichar_toupper(c));
		start = FALSE;
	}
	if (out->len == 0)
		g_string_append_c(out, '?');
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
ai_gui_sidebar_model_dispose(GObject *object)
{
	AiGuiSidebarModel *self = AI_GUI_SIDEBAR_MODEL(object);

	if (self->refresh != NULL)
	{
		g_source_destroy(self->refresh);
		g_clear_pointer(&self->refresh, g_source_unref);
	}
	if (self->store != NULL)
		g_signal_handlers_disconnect_by_data(self->store, self);
	g_hash_table_foreach(self->watched, unwatch, self);
	g_hash_table_remove_all(self->watched);
	g_clear_object(&self->store);
	G_OBJECT_CLASS(ai_gui_sidebar_model_parent_class)->dispose(object);
}

static void
ai_gui_sidebar_model_finalize(GObject *object)
{
	AiGuiSidebarModel *self = AI_GUI_SIDEBAR_MODEL(object);

	g_ptr_array_unref(self->rows);
	g_hash_table_unref(self->watched);
	g_strfreev(self->collapsed);
	g_strfreev(self->order);
	g_free(self->project);
	g_free(self->needle);
	G_OBJECT_CLASS(ai_gui_sidebar_model_parent_class)->finalize(object);
}

static void
ai_gui_sidebar_model_class_init(AiGuiSidebarModelClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_sidebar_model_dispose;
	G_OBJECT_CLASS(klass)->finalize = ai_gui_sidebar_model_finalize;
	/* after ::items-changed, and when only the projects' marks changed */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_sidebar_model_init(AiGuiSidebarModel *self)
{
	self->rows = g_ptr_array_new_with_free_func(g_object_unref);
	self->watched = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
}
