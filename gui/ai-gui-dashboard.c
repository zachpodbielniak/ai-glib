/*
 * ai-gui-dashboard.c - What needs you, what works, and every project
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two sources: the conversations of the store, which ai-tui and threads
 * without a window share, and the registry of programs that run now
 * (AiWorkSession). A record of the registry that is one of the store's
 * conversations is not a second row. Reading the registry is files, so it
 * is done on a worker.
 */

#include <string.h>

#include "ai-gui-dashboard.h"
#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-keys.h"
#include "ai-gui-rail.h"
#include "ai-gui-sidebar-model.h"
#include "ai-gui-work.h"
#include "harness/ai-project-rows.h"

#define AI_GUI_DASHBOARD_INTERVAL_MS (2000)
#define DASHBOARD_RECENT             (6)

struct _AiGuiDashboard
{
	GtkWidget parent_instance;

	AiGuiWindow       *window;       /* borrowed: it holds this; NULL in a test */
	AiGuiSessionStore *store;
	AiGuiSidebarModel *model;        /* the projects, as the rail has them */
	gchar             *registry;
	GPtrArray         *rows;         /* AiWorkSession, as read last */
	gchar             *projection;
	gboolean           polling;
	gboolean           reading;
	GSource           *tick;
	GCancellable      *cancellable;

	GtkWidget *box;
	GtkWidget *notice;
	GtkWidget *summary;
	GtkWidget *content;
};

G_DEFINE_FINAL_TYPE(AiGuiDashboard, ai_gui_dashboard, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_ACTIVATED,
	SIGNAL_RESUME,
	SIGNAL_WORKTREE,
	SIGNAL_PROJECT,
	SIGNAL_CLOSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

const gchar *
ai_gui_dashboard_css(void)
{
	return
	"aidashboard { background: @window_bg_color; }\n"
	".ai-dash-section { font-size: 0.86em; font-weight: bold; opacity: 0.75; margin: 14px 4px 6px 4px; }\n"
	".ai-dash-list { padding: 4px; }\n"
	".ai-dash-list > row { border-radius: 10px; padding: 7px 8px; }\n"
	".ai-compact .ai-dash-list > row { padding: 3px 8px; }\n"
	".ai-dash-list .title { font-weight: bold; font-size: 0.97em; }\n"
	".ai-dash-list .detail { font-size: 0.85em; opacity: 0.65; }\n"
	".ai-dash-list .detail.waiting { color: @warning_color; opacity: 1; }\n"
	".ai-dash-list .detail.failed { color: @error_color; opacity: 1; }\n"
	".ai-dash-list .detail.working { color: @accent_color; opacity: 1; }\n"
	".ai-dash-list .when { font-size: 0.78em; opacity: 0.55; }\n"
	".ai-dash-list.needs { border-color: alpha(@warning_color, 0.45); }\n"
	".ai-dash-project { padding: 10px 12px; border-radius: 14px; font-weight: normal; }\n"
	".ai-dash-project .title { font-weight: bold; }\n"
	".ai-dash-project .detail { font-size: 0.8em; opacity: 0.6; }\n"
	".ai-dash-summary { opacity: 0.7; }\n";
}

static const gchar *
row_field(AiWorkSession *work, const gchar *name)
{
	const gchar *value = ai_work_session_get_field(work, name);

	return value != NULL ? value : "";
}

static void
dashboard_notify(AiGuiDashboard *self, const gchar *text)
{
	g_autofree gchar *escaped = g_markup_escape_text(text != NULL ? text : "", -1);

	adw_banner_set_title(ADW_BANNER(self->notice), escaped);
	adw_banner_set_revealed(ADW_BANNER(self->notice), text != NULL);
}

/* The store's conversation that @work is the running side of. */
static AiGuiSession *
session_of(AiGuiDashboard *self, AiWorkSession *work)
{
	AiGuiSession *session;
	guint i;

	if (self->store == NULL)
		return NULL;
	session = ai_gui_session_store_lookup(self->store, row_field(work, "loop-owner"));
	if (session == NULL)
		session = ai_gui_session_store_lookup(self->store, ai_work_session_get_id(work));
	for (i = 0; session == NULL && i < ai_gui_session_store_get_n_sessions(self->store); i++)
	{
		AiGuiSession *each = ai_gui_session_store_get(self->store, i);
		AiWorkSession *theirs = ai_gui_session_get_work(each);

		if (theirs != NULL && g_strcmp0(ai_work_session_get_id(theirs), ai_project_row_key(work)) == 0)
			session = each;
	}
	return session;
}

/* ================================================================
 * Rows
 * ================================================================ */

static void
on_focus_ready(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiDashboard) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_gui_work_focus_pane_finish(result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		dashboard_notify(self, error->message);
}

static void
on_row_activated(GtkListBox *list, GtkListBoxRow *row, gpointer user_data)
{
	AiGuiDashboard *self = user_data;
	AiGuiSession *session = g_object_get_data(G_OBJECT(row), "ai-session");
	AiWorkSession *work = g_object_get_data(G_OBJECT(row), "ai-work");

	dashboard_notify(self, NULL);
	if (session != NULL)
		g_signal_emit(self, signals[SIGNAL_ACTIVATED], 0, session);
	else if (work != NULL)
		/* It belongs to an ai-tui somewhere, which this window can bring to
		 * the front without having it. */
		ai_gui_work_focus_pane_async(work, self->cancellable, on_focus_ready, g_object_ref(self));
}

static void
on_resume_clicked(GtkButton *button, gpointer user_data)
{
	dashboard_notify(user_data, NULL);
	g_signal_emit(user_data, signals[SIGNAL_RESUME], 0, g_object_get_data(G_OBJECT(button), "ai-work"));
}

static void
on_worktree_clicked(GtkButton *button, gpointer user_data)
{
	dashboard_notify(user_data, NULL);
	g_signal_emit(user_data, signals[SIGNAL_WORKTREE], 0, g_object_get_data(G_OBJECT(button), "ai-work"));
}

static void
on_link_clicked(GtkButton *button, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	if (!ai_gui_work_open_url(g_object_get_data(G_OBJECT(button), "ai-url"), &error))
		dashboard_notify(user_data, error->message);
}

static GtkWidget *
text_line(const gchar *text, const gchar *css_class)
{
	GtkWidget *label = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(label, css_class);
	return label;
}

static GtkWidget *
row_button(GtkWidget *box, const gchar *icon, const gchar *tip, AiWorkSession *work, GCallback callback, gpointer data)
{
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, tip);
	gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
	if (work != NULL)
		g_object_set_data_full(G_OBJECT(button), "ai-work", g_object_ref(work), g_object_unref);
	g_signal_connect(button, "clicked", callback, data);
	gtk_box_append(GTK_BOX(box), button);
	return button;
}

/* One line of a list: @session, or @work when it is nobody's here. */
static GtkWidget *
build_row(AiGuiDashboard *self, AiGuiSession *session, AiWorkSession *work)
{
	GtkWidget *row = gtk_list_box_row_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	g_autofree gchar *project = NULL;
	g_autofree gchar *detail = NULL;
	g_autofree gchar *loops = NULL;
	g_autofree gchar *when = NULL;
	const gchar *title;
	const gchar *css = NULL;
	GtkWidget *line;

	if (session != NULL)
	{
		AiGuiSessionState state = ai_gui_session_get_state(session);
		const gchar *label = ai_gui_session_state_label(state);
		g_autofree gchar *why = ai_gui_session_dup_waiting_text(session);
		const gchar *last = state == AI_GUI_SESSION_WORKING ? ai_gui_session_get_activity(session) : why;

		css = state == AI_GUI_SESSION_WAITING ? "waiting" : state == AI_GUI_SESSION_FAILED ? "failed"
			: state == AI_GUI_SESSION_WORKING ? "working" : NULL;
		if (last == NULL || *last == '\0')
			last = ai_gui_session_get_field(session, "preview");
		project = ai_project_label_for_path(ai_gui_session_get_project(session));
		title = ai_gui_session_get_title(session);
		detail = g_strdup_printf("%s%s%s%s%s%s", project, label != NULL ? " · " : "", label != NULL ? _(label) : "",
			last != NULL ? " · " : "", last != NULL ? last : "",
			ai_gui_session_get_external(session) ? _(" · started by text from outside") : "");
		g_strdelimit(detail, "\n\r\t", ' ');
		when = ai_gui_format_relative_time(ai_gui_session_get_updated_at(session));
		loops = ai_gui_session_dup_loop_summary(session);
		g_object_set_data_full(G_OBJECT(row), "ai-session", g_object_ref(session), g_object_unref);
	}
	else
	{
		const gchar *status = row_field(work, "status");

		css = g_str_equal(status, "INPUT") ? "waiting" : g_str_equal(status, "ERROR") ? "failed"
			: g_str_equal(status, "WORK") ? "working" : NULL;
		project = ai_project_label_for_path(row_field(work, "project"));
		title = *row_field(work, "title") != '\0' ? row_field(work, "title") : _("Untitled");
		detail = g_strdup_printf("%s · %s · %s · %s", project, status, ai_gui_provider_label(row_field(work, "provider")),
			row_field(work, "activity"));
		if (*row_field(work, "loop-owner") != '\0')
			loops = ai_loop_store_dup_summary(NULL, row_field(work, "loop-owner"), g_get_real_time());
	}
	g_object_set_data_full(G_OBJECT(row), "ai-work", work != NULL ? g_object_ref(work) : NULL, g_object_unref);

	gtk_box_append(GTK_BOX(box), ai_gui_avatar_new(project, 30));
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_widget_set_valign(lines, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(lines), text_line(title, "title"));
	line = text_line(detail, "detail");
	if (css != NULL)
		gtk_widget_add_css_class(line, css);
	gtk_box_append(GTK_BOX(lines), line);
	if (loops != NULL)
		gtk_box_append(GTK_BOX(lines), text_line(loops, "detail"));
	gtk_box_append(GTK_BOX(box), lines);

	if (work != NULL)
	{
		g_auto(GStrv) links = ai_work_session_dup_links(work);
		guint i;

		for (i = 0; links != NULL && links[i] != NULL && i < 3; i++)
		{
			const gchar *name = ai_work_session_get_link_title(work, links[i]);
			GtkWidget *button = row_button(box, "web-browser-symbolic", name != NULL ? name : links[i], NULL,
				G_CALLBACK(on_link_clicked), self);

			g_object_set_data_full(G_OBJECT(button), "ai-url", g_strdup(links[i]), g_free);
		}
		if (session == NULL && ai_gui_work_can_resume(work))
			row_button(box, "media-playback-start-symbolic", _("Go on with it in a new conversation"), work,
				G_CALLBACK(on_resume_clicked), self);
		if (session == NULL)
			row_button(box, "list-add-symbolic", _("New conversation in a worktree of this checkout"), work,
				G_CALLBACK(on_worktree_clicked), self);
	}
	if (when != NULL)
		gtk_box_append(GTK_BOX(box), text_line(when, "when"));
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
	{
		g_autofree gchar *spoken = g_strdup_printf("%s, %s", title, detail);

		gtk_accessible_update_property(GTK_ACCESSIBLE(row), GTK_ACCESSIBLE_PROPERTY_LABEL, spoken, -1);
	}
	return row;
}

static GtkWidget *
add_section(AiGuiDashboard *self, const gchar *title, const gchar *css_class)
{
	GtkWidget *heading = gtk_label_new(title);
	GtkWidget *list = gtk_list_box_new();

	gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
	gtk_widget_add_css_class(heading, "ai-dash-section");
	gtk_widget_add_css_class(list, "ai-card");
	gtk_widget_add_css_class(list, "ai-dash-list");
	if (css_class != NULL)
		gtk_widget_add_css_class(list, css_class);
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(list), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
	g_signal_connect(list, "row-activated", G_CALLBACK(on_row_activated), self);
	gtk_box_append(GTK_BOX(self->content), heading);
	gtk_box_append(GTK_BOX(self->content), list);
	return list;
}

static void
on_project_clicked(GtkButton *button, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_PROJECT], 0, g_object_get_data(G_OBJECT(button), "ai-project-path"));
}

static GtkWidget *
build_project(AiGuiDashboard *self, const gchar *path, const gchar *label, guint n, AiGuiSessionState state, guint unread)
{
	GtkWidget *button = gtk_button_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	const gchar *word = ai_gui_session_state_label(state);
	g_autofree gchar *root = g_str_has_suffix(path, "/.git") ? g_path_get_dirname(path) : g_strdup(path);
	g_autofree gchar *detail = NULL;
	g_autofree gchar *tip = g_strdup_printf(_("New conversation in %s"), root);
	g_autoptr(GString) counts = g_string_new(NULL);
	GtkWidget *name = text_line(label, "title");
	GtkWidget *line;

	g_string_append_printf(counts, ngettext_gui("%u session", "%u sessions", n), n);
	if (unread > 0)
		g_string_append_printf(counts, _(", %u unread"), unread);
	detail = word != NULL ? g_strdup_printf("%s · %s", _(word), counts->str) : g_strdup(counts->str);
	line = text_line(detail, "detail");
	gtk_label_set_width_chars(GTK_LABEL(name), 18);
	gtk_box_append(GTK_BOX(box), ai_gui_avatar_new(label, 34));
	gtk_box_append(GTK_BOX(lines), name);
	gtk_box_append(GTK_BOX(lines), line);
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(box), lines);
	gtk_button_set_child(GTK_BUTTON(button), box);
	gtk_widget_add_css_class(button, "ai-dash-project");
	gtk_widget_set_tooltip_text(button, tip);
	gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
	g_object_set_data_full(G_OBJECT(button), "ai-project-path", g_steal_pointer(&root), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_project_clicked), self);
	return button;
}

/* ================================================================
 * Everything
 * ================================================================ */

static gint
compare_oldest(gconstpointer a, gconstpointer b)
{
	gint64 first = ai_gui_session_get_updated_at((AiGuiSession *)a);
	gint64 second = ai_gui_session_get_updated_at((AiGuiSession *)b);

	return first < second ? -1 : first > second ? 1 : 0;
}

/* A question before a failure before an answer nobody has read; of each,
 * whoever asked an hour ago is stuck for one. */
static gint
compare_urgent(gconstpointer a, gconstpointer b)
{
	static const gint ranks[] = { 2, 2, 0, 1 };
	gint first = ranks[MIN((guint)ai_gui_session_get_state((AiGuiSession *)a), G_N_ELEMENTS(ranks) - 1)];
	gint second = ranks[MIN((guint)ai_gui_session_get_state((AiGuiSession *)b), G_N_ELEMENTS(ranks) - 1)];

	return first != second ? first - second : compare_oldest(a, b);
}

static gint
compare_newest(gconstpointer a, gconstpointer b)
{
	return compare_oldest(b, a);
}

/* Which registry record a conversation has, for its buttons. */
static AiWorkSession *
work_of(AiGuiDashboard *self, AiGuiSession *session)
{
	guint i;

	for (i = 0; self->rows != NULL && i < self->rows->len; i++)
		if (session_of(self, g_ptr_array_index(self->rows, i)) == session)
			return g_ptr_array_index(self->rows, i);
	return ai_gui_session_get_work(session);
}

static void
fill_section(AiGuiDashboard *self, const gchar *title, const gchar *css_class, GList *sessions, guint most)
{
	GtkWidget *list;
	GList *iter;

	if (sessions == NULL)
		return;
	list = add_section(self, title, css_class);
	for (iter = sessions; iter != NULL && most > 0; iter = iter->next, most--)
		gtk_list_box_append(GTK_LIST_BOX(list), build_row(self, iter->data, work_of(self, iter->data)));
}

static void
dashboard_rebuild(AiGuiDashboard *self)
{
	g_autoptr(GList) needs = NULL;
	g_autoptr(GList) working = NULL;
	g_autoptr(GList) recent = NULL;
	g_autoptr(GHashTable) known = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GPtrArray) projects = NULL;
	GtkWidget *elsewhere = NULL;
	GtkWidget *flow;
	GtkWidget *child;
	guint n = self->store != NULL ? ai_gui_session_store_get_n_sessions(self->store) : 0;
	guint i;

	while ((child = gtk_widget_get_first_child(self->content)) != NULL)
		gtk_box_remove(GTK_BOX(self->content), child);

	for (i = 0; i < n; i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);
		AiGuiSessionState state = ai_gui_session_get_state(session);
		gboolean unread = ai_gui_session_get_unread(session);

		if (state == AI_GUI_SESSION_WAITING)
			needs = g_list_prepend(needs, session);
		else if (ai_gui_session_get_lifecycle(session) == AI_THREAD_ARCHIVED)
			continue;
		else if (state == AI_GUI_SESSION_WORKING)
			working = g_list_prepend(working, session);
		else if (unread && ai_gui_session_get_lifecycle(session) != AI_THREAD_SNOOZED)
			needs = g_list_prepend(needs, session);
		else
			recent = g_list_prepend(recent, session);
	}
	needs = g_list_sort(needs, compare_urgent);
	working = g_list_sort(working, compare_newest);
	recent = g_list_sort(recent, compare_newest);
	{
		g_autofree gchar *text = g_strdup_printf(_("%u for you, %u working, %u in all"),
			g_list_length(needs), g_list_length(working), n);

		gtk_label_set_text(GTK_LABEL(self->summary), text);
	}
	fill_section(self, _("Needs you"), "needs", needs, G_MAXUINT);
	fill_section(self, _("Working"), NULL, working, G_MAXUINT);

	for (i = 0; self->rows != NULL && i < self->rows->len; i++)
	{
		AiWorkSession *work = g_ptr_array_index(self->rows, i);

		if (g_object_get_data(G_OBJECT(work), "ai-project-placeholder") != NULL || session_of(self, work) != NULL)
			continue;
		if (elsewhere == NULL)
			elsewhere = add_section(self, _("In other windows"), NULL);
		gtk_list_box_append(GTK_LIST_BOX(elsewhere), build_row(self, NULL, work));
	}
	fill_section(self, _("Recent"), NULL, recent, DASHBOARD_RECENT);

	/* ---- projects, of the conversations and the registered ones ---- */
	child = gtk_label_new(_("Projects"));
	gtk_label_set_xalign(GTK_LABEL(child), 0.0f);
	gtk_widget_add_css_class(child, "ai-dash-section");
	gtk_box_append(GTK_BOX(self->content), child);
	flow = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 8);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 8);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 4);
	gtk_box_append(GTK_BOX(self->content), flow);
	if (self->model != NULL)
		projects = ai_gui_sidebar_model_dup_projects(self->model);
	for (i = 0; projects != NULL && i < projects->len; i++)
	{
		const AiGuiProject *project = g_ptr_array_index(projects, i);

		g_hash_table_add(known, project->path);
		gtk_flow_box_append(GTK_FLOW_BOX(flow), build_project(self, project->path, project->label,
			project->n_sessions, project->state, project->n_unread));
	}
	for (i = 0; self->rows != NULL && i < self->rows->len; i++)
	{
		const gchar *path = row_field(g_ptr_array_index(self->rows, i), "project");
		g_autofree gchar *label = NULL;

		if (*path == '\0' || !g_hash_table_add(known, (gpointer)path))
			continue;
		label = ai_project_label_for_path(path);
		gtk_flow_box_append(GTK_FLOW_BOX(flow), build_project(self, path, label, 0, AI_GUI_SESSION_IDLE, 0));
	}
}

/* Not on every look: a rebuilt row loses the keyboard and a click. */
static gchar *
dashboard_projection(AiGuiDashboard *self)
{
	static const gchar *fields[] = {
		"project", "title", "provider", "pane", "activity", "status", "loop-owner", NULL
	};
	GString *out = g_string_new(NULL);
	guint i;
	guint j;

	for (i = 0; self->store != NULL && i < ai_gui_session_store_get_n_sessions(self->store); i++)
	{
		AiGuiSession *session = ai_gui_session_store_get(self->store, i);
		g_autofree gchar *when = ai_gui_format_relative_time(ai_gui_session_get_updated_at(session));
		g_autofree gchar *loops = ai_gui_session_dup_loop_summary(session);

		g_string_append_printf(out, "%s\n%s\n%s\n%d %d %d\n%s\n%s\n%s\n", ai_gui_session_get_id(session),
			ai_gui_session_get_title(session), ai_gui_session_get_project(session), (gint)ai_gui_session_get_state(session),
			ai_gui_session_get_unread(session), (gint)ai_gui_session_get_lifecycle(session), when, loops != NULL ? loops : "",
			ai_gui_session_get_state(session) == AI_GUI_SESSION_WORKING && ai_gui_session_get_activity(session) != NULL
				? ai_gui_session_get_activity(session) : "");
	}
	for (i = 0; self->rows != NULL && i < self->rows->len; i++)
	{
		AiWorkSession *row = g_ptr_array_index(self->rows, i);
		g_auto(GStrv) links = ai_work_session_dup_links(row);

		g_string_append_printf(out, "%s\n", ai_project_row_key(row));
		for (j = 0; fields[j] != NULL; j++)
			g_string_append_printf(out, "%s\n", row_field(row, fields[j]));
		for (j = 0; links != NULL && links[j] != NULL; j++)
			g_string_append_printf(out, "%s\n", links[j]);
	}
	return g_string_free(out, FALSE);
}

static void
dashboard_sync(AiGuiDashboard *self)
{
	g_autofree gchar *projection = dashboard_projection(self);

	if (g_strcmp0(self->projection, projection) == 0)
		return;
	g_free(self->projection);
	self->projection = g_steal_pointer(&projection);
	dashboard_rebuild(self);
}

static void
read_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	GPtrArray *rows = ai_gui_work_list(data, &error);

	if (rows != NULL)
		g_task_return_pointer(task, rows, (GDestroyNotify)g_ptr_array_unref);
	else
		g_task_return_error(task, error);
}

static void
on_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiDashboard) self = user_data;
	g_autoptr(GError) error = NULL;
	GPtrArray *rows = g_task_propagate_pointer(G_TASK(result), &error);

	self->reading = FALSE;
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (rows == NULL)
		dashboard_notify(self, error != NULL ? error->message : _("The registry of running sessions cannot be read."));
	else
	{
		g_clear_pointer(&self->rows, g_ptr_array_unref);
		self->rows = rows;
	}
	dashboard_sync(self);
}

void
ai_gui_dashboard_refresh(AiGuiDashboard *self)
{
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_GUI_IS_DASHBOARD(self));

	if (self->reading)
		return;
	self->reading = TRUE;
	task = g_task_new(NULL, self->cancellable, on_read, g_object_ref(self));
	g_task_set_task_data(task, g_strdup(self->registry), g_free);
	g_task_run_in_thread(task, read_thread);
}

static gboolean
on_tick(gpointer user_data)
{
	ai_gui_dashboard_refresh(user_data);
	return G_SOURCE_CONTINUE;
}

void
ai_gui_dashboard_set_polling(AiGuiDashboard *self, gboolean polling)
{
	g_return_if_fail(AI_GUI_IS_DASHBOARD(self));

	if (self->polling == polling)
		return;
	self->polling = polling;
	if (!polling)
	{
		g_source_destroy(self->tick);
		g_clear_pointer(&self->tick, g_source_unref);
		return;
	}
	dashboard_sync(self);
	ai_gui_dashboard_refresh(self);
	self->tick = g_timeout_source_new(AI_GUI_DASHBOARD_INTERVAL_MS);
	g_source_set_callback(self->tick, on_tick, self, NULL);
	g_source_attach(self->tick, g_main_context_get_thread_default());
}

void
ai_gui_dashboard_set_store(AiGuiDashboard *self, AiGuiSessionStore *store)
{
	g_return_if_fail(AI_GUI_IS_DASHBOARD(self));

	g_set_object(&self->store, store);
	g_clear_object(&self->model);
	if (store != NULL)
		self->model = ai_gui_sidebar_model_new(store);
}

void
ai_gui_dashboard_set_registry(AiGuiDashboard *self, const gchar *directory)
{
	g_return_if_fail(AI_GUI_IS_DASHBOARD(self));
	g_set_str(&self->registry, directory);
}

static void
on_banner_closed(AdwBanner *banner, gpointer user_data)
{
	dashboard_notify(user_data, NULL);
}

GtkWidget *
ai_gui_dashboard_new(AiGuiWindow *window)
{
	AiGuiDashboard *self = g_object_new(AI_GUI_TYPE_DASHBOARD, NULL);
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *clamp = adw_clamp_new();
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *title = gtk_label_new(_("Dashboard"));

	self->window = window;
	self->notice = adw_banner_new("");
	adw_banner_set_button_label(ADW_BANNER(self->notice), _("Close"));
	g_signal_connect(self->notice, "button-clicked", G_CALLBACK(on_banner_closed), self);
	gtk_box_append(GTK_BOX(self->box), self->notice);

	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_widget_add_css_class(title, "title-2");
	self->summary = text_line("", "ai-dash-summary");
	gtk_box_append(GTK_BOX(names), title);
	gtk_box_append(GTK_BOX(names), self->summary);
	gtk_widget_set_hexpand(names, TRUE);
	gtk_box_append(GTK_BOX(top), names);
	if (window != NULL)
	{
		AiGuiKeys *keys = ai_gui_window_get_keys(window);
		static const gchar *buttons[][3] = {
			{ "list-add-symbolic", "new-session", N_("New session") },
			{ "folder-open-symbolic", "open-project", N_("Open a project") },
			{ "edit-find-symbolic", "search-sessions", N_("Search every session") }
		};
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(buttons); i++)
		{
			GtkWidget *button = ai_gui_keys_icon_button(keys, buttons[i][0], buttons[i][1], _(buttons[i][2]));

			gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
			gtk_box_append(GTK_BOX(top), button);
		}
	}
	gtk_box_append(GTK_BOX(page), top);
	self->content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(page), self->content);
	gtk_widget_set_margin_start(page, 16);
	gtk_widget_set_margin_end(page, 16);
	gtk_widget_set_margin_top(page, 8);
	gtk_widget_set_margin_bottom(page, 24);
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 980);
	adw_clamp_set_child(ADW_CLAMP(clamp), page);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);
	gtk_widget_set_vexpand(scroller, TRUE);
	gtk_box_append(GTK_BOX(self->box), scroller);
	return GTK_WIDGET(self);
}

static void
ai_gui_dashboard_dispose(GObject *object)
{
	AiGuiDashboard *self = AI_GUI_DASHBOARD(object);

	ai_gui_dashboard_set_polling(self, FALSE);
	g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->model);
	g_clear_object(&self->store);
	g_clear_pointer(&self->box, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_dashboard_parent_class)->dispose(object);
}

static void
ai_gui_dashboard_finalize(GObject *object)
{
	AiGuiDashboard *self = AI_GUI_DASHBOARD(object);

	g_clear_object(&self->cancellable);
	g_clear_pointer(&self->rows, g_ptr_array_unref);
	g_free(self->registry);
	g_free(self->projection);
	G_OBJECT_CLASS(ai_gui_dashboard_parent_class)->finalize(object);
}

static void
ai_gui_dashboard_class_init(AiGuiDashboardClass *klass)
{
	GType type = G_TYPE_FROM_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_dashboard_dispose;
	G_OBJECT_CLASS(klass)->finalize = ai_gui_dashboard_finalize;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(GTK_WIDGET_CLASS(klass), "aidashboard");

	/* (AiGuiSession): show it */
	signals[SIGNAL_ACTIVATED] = g_signal_new("session-activated", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_GUI_TYPE_SESSION);
	/* (AiWorkSession): its program is gone, and its provider's session is named */
	signals[SIGNAL_RESUME] = g_signal_new("resume-requested", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_TYPE_WORK_SESSION);
	/* (AiWorkSession): a worktree of its checkout */
	signals[SIGNAL_WORKTREE] = g_signal_new("worktree-requested", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, AI_TYPE_WORK_SESSION);
	/* (directory): a new conversation there */
	signals[SIGNAL_PROJECT] = g_signal_new("project-requested", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_CLOSED] = g_signal_new("closed", type, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);
}

static void
ai_gui_dashboard_init(AiGuiDashboard *self)
{
	self->cancellable = g_cancellable_new();
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
}
